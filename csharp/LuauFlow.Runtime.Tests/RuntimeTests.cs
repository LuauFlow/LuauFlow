// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using LuauFlow.Runtime;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol;
using LuauFlow.Validation;
using Microsoft.VisualStudio.TestTools.UnitTesting;

[TestClass, DoNotParallelize]
public sealed class RuntimeTests
{
    private static readonly DirectoryScriptSource Scripts = new(Path.Combine(AppContext.BaseDirectory, "Scripts"));
    private static LuauFlowOptions Options(string entry = "agent") => new(Scripts, "@game/" + entry);
    [TestMethod] public void NativeAndManagedMatch10K() => StringAssert.Contains(Lockstep.Run(AppContext.BaseDirectory), "10000 frames matched");
    [TestMethod] public void InvalidInboundStatusMatchesNativeCodes()
    {
        var options = LuauFlowOptions.CoreDeterministic(Scripts, "@game/lockstep", 777);
        options.Actions.Add(("Wave", 7, 60));
        using var runtime = LuauFlowRuntime.Create(options);
        runtime.RegisterDriver(options.Driver);
        Assert.IsTrue(runtime.Boot());
        Assert.AreEqual(LfSubmitStatus.InvalidSchema, runtime.WriteInbound(ushort.MaxValue, default, default, 1, 1));
        Assert.AreEqual(LfSubmitStatus.InvalidProducerKey,
            runtime.WriteInbound(Signal.MessageId, default, new byte[Signal.WireSize], ulong.MaxValue, 1));
    }

    [TestMethod] public void PerformancePoliciesAreFrozenAndOptional()
    {
        var options = Options();
        Assert.IsNull(options.PerformanceConfig);
        options.PerformanceConfig = new LfRuntimePerformanceConfig
            { GarbageCollection = LfGCMode.Fixed, WatchdogClockInterval = 16 };
        using var rt = LuauFlowRuntime.Create(options);
        Assert.IsTrue((rt.Features & LfRuntimeFeatures.PerformanceConfig) != 0);
        options.PerformanceConfig.WatchdogClockInterval = 3;
        rt.RegisterDriver(rt.DriverMode);
        Assert.IsTrue(rt.Boot() && rt.PolicyHash == 0);
        Assert.ThrowsException<InvalidOperationException>(() => LuauFlowRuntime.Create(options));
        options.PerformanceConfig.WatchdogClockInterval = 1;
        options.PerformanceConfig.GarbageCollection = (LfGCMode)256;
        Assert.ThrowsException<InvalidOperationException>(() => LuauFlowRuntime.Create(options));
    }

    [TestMethod] public void QueueOptionsAndMemorySnapshot()
    {
        var options = Options();
        options.QueueConfig = LfRuntimeQueueConfig.ObjectOnly(17);
        using var light = LuauFlowRuntime.Create(options);
        options.QueueConfig.EnableWorkerStaging = true;
        Assert.IsFalse(light.TryGetNativeMemoryStats(out _));
        var driver = light.RegisterDriver(light.DriverMode);
        Assert.IsTrue(light.Boot());
        Assert.IsTrue(light.TryGetNativeMemoryStats(out var memory));
        Assert.IsTrue(memory.VMBytes > 0 && memory.WorkerRecordBytes == 0 && memory.WorkerShardBytes == 0);
        Assert.AreNotEqual(0UL, light.PolicyHash);
        bool blocked = false;
        light.Outbound += (in LfOutboundFrame frame) => blocked = !light.TryGetNativeMemoryStats(out _);
        Assert.AreEqual(LfStepStatus.Ok, light.ExecuteStep(driver, 1, .02));
        Assert.IsTrue(blocked);

        Assert.ThrowsException<InvalidOperationException>(() => LuauFlowRuntime.Create(options));
        options.QueueConfig = new LfRuntimeQueueConfig();
        using var full = LuauFlowRuntime.Create(options);
        full.RegisterDriver(full.DriverMode);
        Assert.IsTrue(full.Boot() && full.PolicyHash == 0);
        Assert.IsTrue(full.TryGetNativeMemoryStats(out var large));
        Assert.IsTrue(large.WorkerRecordBytes > 0 && large.ControlQueueBytes > memory.ControlQueueBytes);
        Assert.AreEqual(72, Marshal.SizeOf<LfRuntimeNativeMemoryStats>());
        long before = GC.GetAllocatedBytesForCurrentThread();
        for (int i = 0; i < 1000; ++i)
            if (!full.TryGetNativeMemoryStats(out _)) throw new InvalidOperationException();
        Assert.AreEqual(before, GC.GetAllocatedBytesForCurrentThread());
    }

    [TestMethod] public void ReadOnlyStatsRequireClosedStepAndOwner()
    {
        Assert.AreEqual(72, Marshal.SizeOf<LfRuntimeStats>());
        Assert.AreEqual(64, Marshal.OffsetOf<LfRuntimeStats>("FrameIndex").ToInt32());
        using var rt = LuauFlowRuntime.Create(Options());
        var driver = rt.RegisterDriver(rt.DriverMode);
        Assert.IsTrue(rt.Boot());
        bool attempted = false, rejected = false;
        rt.Outbound += (in LfOutboundFrame frame) => { attempted = true; rejected = !rt.TryGetStats(out _); };
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, 7, .02));
        Assert.IsTrue(attempted && rejected);
        Assert.IsTrue(rt.TryGetStats(out var s));
        Assert.IsTrue(s.FrameIndex == 7 && s.VMBytes > 0 && s.PeakVMBytes >= s.VMBytes && s.NativeStepNanoseconds > 0);
        var thread = new Thread(() => rejected = !rt.TryGetStats(out _));
        thread.Start();
        thread.Join();
        Assert.IsTrue(rejected);
        rt.Dispose();
        Assert.IsFalse(rt.TryGetStats(out _));
    }

    [TestMethod] public void DriverAndAbi()
    {
        Assert.AreEqual(24, Marshal.SizeOf<LuauFlowActionTicket>());
        Assert.AreEqual(20, Marshal.OffsetOf<LuauFlowActionTicket>("StartEpoch").ToInt32());
        using var rt = LuauFlowRuntime.Create(Options());
        using var concurrent = LuauFlowRuntime.Create(Options());
        Assert.AreEqual(LfRuntimeState.Uninitialized, concurrent.State);
        var driver = rt.RegisterDriver(rt.DriverMode);
        Assert.ThrowsException<InvalidOperationException>(() => rt.RegisterDriver(rt.DriverMode));
        Assert.IsTrue(rt.Boot());
        Assert.AreEqual(LfStepStatus.InvalidState, rt.ExecuteStep(default, 1, .02));
        var result = LfStepStatus.Ok;
        var thread = new Thread(() => result = rt.ExecuteStep(driver, 1, .02));
        thread.Start(); thread.Join();
        Assert.AreEqual(LfStepStatus.Busy, result);
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, uint.MaxValue, .02));
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, 0, .02));
        Assert.AreEqual(LfStepStatus.InvalidArgument, rt.ExecuteStep(driver, 0, .02));
        Assert.AreEqual(0u, rt.HotReload("@game/not-loaded").Count);
    }

    private sealed class ImmediateExecutor : ILuauFlowDispatcher
    {
        private readonly LuauFlowRuntime _runtime;
        public int Accepted;
        public ImmediateExecutor(LuauFlowRuntime runtime) => _runtime = runtime;
        public bool Dispatch(in LfMessageView message, in LuauFlowActionTicket ticket, bool hasTicket)
        {
            if (!hasTicket || message.MessageId != LuauFlow.Protocol.CoreRealtime.MoveToEntity.MessageId ||
                message.PayloadTarget.Raw == 0 || message.PayloadTarget.Raw != message.Target.Raw ||
                _runtime.SubmitActionDone(ticket, ActionResult.Succeeded) != LfSubmitStatus.Ok)
                throw new InvalidOperationException("Missing target or receipt");
            ++Accepted;
            return true;
        }
        public void FlushFrame() { }
        public void OnRuntimeUnavailable(ulong runtimeId, LfUnavailableReason reason) { }
    }

    [TestMethod] public void ActiveDispatchDoesNotAllocateAfterWarmup()
    {
        using var runtime = LuauFlowRuntime.Create(Options("alloc"));
        var driver = runtime.RegisterDriver(runtime.DriverMode);
        var executor = new ImmediateExecutor(runtime);
        runtime.RegisterDispatcher(LfHostType.Object, executor);
        Assert.IsTrue(runtime.Boot());
        Assert.AreNotEqual(0UL, runtime.CreateEntity(LfHostType.Object, runtime.InternName("Agent")).Raw);
        for (uint step = 1; step <= 256; ++step)
            Assert.AreEqual(LfStepStatus.Ok, runtime.ExecuteStep(driver, step, .02));
        long before = GC.GetAllocatedBytesForCurrentThread();
        var probe = new byte[512];
        long positive = GC.GetAllocatedBytesForCurrentThread() - before;
        GC.KeepAlive(probe);
        Assert.IsTrue(positive >= 512);
        before = GC.GetAllocatedBytesForCurrentThread();
        for (uint step = 257; step <= 1280; ++step)
            if (runtime.ExecuteStep(driver, step, .02) != LfStepStatus.Ok)
                throw new InvalidOperationException("Step failed", runtime.LastError);
        long bytes = GC.GetAllocatedBytesForCurrentThread() - before;
        Assert.AreEqual(1280, executor.Accepted);
        Assert.AreEqual(0L, bytes);
    }

    private sealed class FailingProvider : ILuauFlowQueryProvider
    {
        internal LuauFlowRuntime? Captured;
        public void RegisterQueries(LuauFlowRuntime runtime)
        {
            Captured = runtime;
            Assert.ThrowsException<InvalidOperationException>(() => runtime.Dispose());
            throw new ApplicationException();
        }
    }
    [TestMethod] public void FailedSetupDoesNotAffectOtherSessions()
    {
        var provider = new FailingProvider();
        var options = Options();
        options.Queries.Add(provider);
        Assert.ThrowsException<ApplicationException>(() => LuauFlowRuntime.Create(options));
        using var active = LuauFlowRuntime.Create(Options());
        provider.Captured!.Dispose();
        using var concurrent = LuauFlowRuntime.Create(Options());
        Assert.AreEqual(LfRuntimeState.Uninitialized, concurrent.State);
    }

    [TestMethod] public void BadPresetsAndCatalog()
    {
        var options = Options();
        options.Driver = LuauFlowStepDriverMode.ExternalLogicFrame;
        options.Authority = CompletionAuthority.ProjectSimulation;
        options.Deterministic = true;
        Assert.ThrowsException<ArgumentException>(() => LuauFlowRuntime.Create(options));
        options.SpawnPolicy = EntitySpawnPolicy.ExternalCommandOnly;
        Assert.ThrowsException<ArgumentException>(() => LuauFlowRuntime.Create(options));
        var det = LuauFlowOptions.CoreDeterministic(Scripts, "@game/lockstep", 777);
        det.ExpectedCatalogHash = 1;
        using var runtime = LuauFlowRuntime.Create(det);
        runtime.RegisterDriver(det.Driver);
        Assert.IsFalse(runtime.Boot());
        Assert.AreEqual(LfRuntimeState.Faulted, runtime.State);
    }

    [TestMethod] public void QueryFailureClosesBorrowBeforeFault()
    {
        using var rt = LuauFlowRuntime.Create(Options("queries"));
        var driver = rt.RegisterDriver(rt.DriverMode);
        int calls = 0, notifications = 0, frames = 0;
        rt.OnRuntimeUnavailable += (_,_) => ++notifications;
        rt.Outbound += (in LfOutboundFrame _) => ++frames;
        rt.RegisterQuery("sample", new[] { LfQueryKind.EntityId, LfQueryKind.Number, LfQueryKind.Bool, LfQueryKind.Vec3 },
            LfQueryKind.Number, args =>
            {
                if (rt.ExecuteStep(driver, 7, .02) != LfStepStatus.Busy || args[3].Vector.Z != 3 || args[0].EntityId == 0)
                    throw new InvalidDataException();
                if (++calls == 1) throw new ApplicationException("query");
                return default;
            }, nullable: true);
        Assert.IsTrue(rt.Boot());
        rt.CreateEntity(LfHostType.Object, rt.InternName("Agent"));
        Assert.AreEqual(LfStepStatus.Faulted, rt.ExecuteStep(driver, 1, .02));
        Assert.AreEqual(2, calls);
        Assert.AreEqual(0, frames);
        Assert.IsInstanceOfType<ApplicationException>(rt.LastError);
        rt.Dispose();
        Assert.AreEqual(1, notifications);
    }

    [TestMethod] public void DispatchFailureAndReboot()
    {
        using var rt = LuauFlowRuntime.Create(Options());
        var driver = rt.RegisterDriver(rt.DriverMode);
        Assert.IsTrue(rt.Boot());
        ulong old = rt.RuntimeId;
        void Fail(in LfOutboundFrame f) => throw new ApplicationException();
        rt.Outbound += Fail;
        Assert.AreEqual(LfStepStatus.Faulted, rt.ExecuteStep(driver, 1, .02));
        rt.Outbound -= Fail;
        rt.Reboot();
        Assert.AreNotEqual(old, rt.RuntimeId);
        Assert.AreEqual(0L, rt.LastDispatchTicks);
        Assert.AreEqual(0L, rt.LastManagedStepTicks);
        rt.Outbound += (in LfOutboundFrame _) => rt.Dispose();
        Assert.AreEqual(LfStepStatus.Ok, rt.ExecuteStep(driver, 1, .02));
        Assert.AreEqual(LfRuntimeState.Disposed, rt.State);
    }

    private sealed class Source : ILuauFlowScriptSource
    {
        public Action? OnRead;
        public bool TryRead(string path, out byte[] bytes)
        { OnRead?.Invoke(); return Scripts.TryRead(path, out bytes); }
    }
    [TestMethod] public void RebootRequestDuringEveryReadIsCoalesced()
    {
        var source = new Source();
        using var rt = LuauFlowRuntime.Create(new LuauFlowOptions(source,"@game/agent"));
        rt.RegisterDriver(rt.DriverMode);
        int notifications = 0;
        rt.OnRuntimeUnavailable += (_,_) => notifications++;
        source.OnRead = rt.Reboot;
        Assert.IsTrue(rt.Boot());
        Assert.AreEqual(1, notifications);
    }

    [TestMethod] public void VfsExceptionDoesNotEscape()
    {
        var source = new Source { OnRead = () => throw new IOException() };
        using var rt = LuauFlowRuntime.Create(new LuauFlowOptions(source,"@game/agent"));
        rt.RegisterDriver(rt.DriverMode);
        Assert.IsFalse(rt.Boot());
        Assert.IsInstanceOfType<IOException>(rt.LastError);
    }

    [TestMethod] public void IsolatedGenerationsAndDrivers()
    {
        var rooms = new LuauFlowRuntime[4];
        var drivers = new LuauFlowStepDriverToken[4];
        var refs = new RuntimeEntityRef[4];
        try
        {
            for (int i = 0; i < rooms.Length; ++i)
            {
                var room = rooms[i] = LuauFlowRuntime.Create(Options());
                drivers[i] = room.RegisterDriver(room.DriverMode);
                Assert.IsTrue(room.Boot());
                refs[i] = new RuntimeEntityRef(room.RuntimeId, room.CreateEntity(LfHostType.Object, room.InternName("Agent")));
                Assert.IsTrue(room.IsCurrent(refs[i]));
                Assert.AreEqual(refs[0].Entity.Raw, refs[i].Entity.Raw);
                if (i != 0) Assert.IsFalse(room.IsCurrent(refs[0]));
            }
            var nested = LfStepStatus.Ok;
            rooms[0].Outbound += (in LfOutboundFrame _) => nested = rooms[1].ExecuteStep(drivers[1], 1, .02);
            Assert.AreEqual(LfStepStatus.Ok, rooms[0].ExecuteStep(drivers[0], 1, .02));
            Assert.AreEqual(LfStepStatus.Busy, nested);
            rooms[0].Fault(new InvalidOperationException());
            Assert.IsTrue(rooms[0].TryGetFaultInfo(out var fault));
            Assert.AreEqual(LfFaultKind.External, fault.Kind);
            for (int i = 0; i < 100; ++i)
            {
                rooms[0].Reboot();
                Assert.IsFalse(rooms[0].IsCurrent(refs[0]));
                Assert.AreEqual(LfStepStatus.Ok, rooms[0].ExecuteStep(drivers[0], 1, .02));
            }
            for (int i = 1; i < rooms.Length; ++i)
                Assert.AreEqual(LfStepStatus.Ok, rooms[i].ExecuteStep(drivers[i], 1, .02));
        }
        finally { foreach (var room in rooms) room?.Dispose(); }
    }

    // Both sources publish the same module path, with disjoint payload ranges.
    private sealed class RoomSource : ILuauFlowScriptSource
    {
        private readonly byte[] _entry;
        public RoomSource(bool neighbor)
        {
            _entry = System.Text.Encoding.UTF8.GetBytes(@"
local boot = require('@luauflow/boot')
local LF = require('@luauflow/core')
local Step = require('@luauflow/step')
local Wire = require('@luauflow/wire')
local Core = require('@luauflow-gen/Core.buffer.gen')
local name = LF.name('sample')
local sign = " + (neighbor ? "-1" : "1") + @"
Step.onPostStep(function()
    local value = sign * LF.det.randRange(1, 1000000)
    assert(Core.write_EmitSignal(Wire.out, 0, name, value, 0))
end)
return boot");
        }

        public bool TryRead(string path, out byte[] bytes)
        {
            if (path != "@game/room.luau") return Scripts.TryRead(path, out bytes);
            bytes = _entry;
            return true;
        }
    }

    private static void CheckRoomSignal(in LfOutboundFrame frame, uint expectedFrame, int sign)
    {
        if (frame.FrameIndex != expectedFrame || frame.MessageCount != 1 ||
            !LfWire.TryReadMessageHeader(frame.Bytes.Slice(LfWire.FrameHeaderSize), out var header) ||
            header.MessageId != EmitSignal.MessageId ||
            !EmitSignal.TryRead(frame.Bytes.Slice(LfWire.FrameHeaderSize + LfWire.MessageHeaderSize), out var signal) ||
            Math.Sign(signal.Param) != sign)
            throw new InvalidDataException("Wrong room signal at frame " + expectedFrame);
    }

    [TestMethod] public void LockstepSurvivesNeighborRebootAndReversedBootOrder()
    {
        const int count = 10000;
        var frames = new byte[count][];
        var hashes = new ulong[count];
        foreach (bool reverse in new[] { false, true })
        {
            using var target = LuauFlowRuntime.Create(LuauFlowOptions.CoreDeterministic(new RoomSource(false), "@game/room", 777));
            using var neighbor = LuauFlowRuntime.Create(LuauFlowOptions.CoreDeterministic(new RoomSource(true), "@game/room", 777));
            var driver = target.RegisterDriver(target.DriverMode);
            var other = neighbor.RegisterDriver(neighbor.DriverMode);
            Assert.IsTrue((reverse ? neighbor : target).Boot());
            Assert.IsTrue((reverse ? target : neighbor).Boot());
            int observed = 0, neighborObserved = 0;
            uint otherFrame = 0;
            neighbor.Outbound += (in LfOutboundFrame f) =>
            {
                CheckRoomSignal(f, otherFrame, -1);
                ++neighborObserved;
            };
            target.Outbound += (in LfOutboundFrame f) =>
            {
                CheckRoomSignal(f, (uint)observed + 1, 1);
                if (!reverse) frames[observed] = f.Bytes.ToArray();
                else if (!f.Bytes.SequenceEqual(frames[observed]))
                    throw new InvalidDataException("Outbound changed at frame " + f.FrameIndex);
                ++observed;
            };
            for (uint i = 1; i <= count; ++i)
            {
                if (reverse && i == count / 2 + 1)
                {
                    ulong oldId = neighbor.RuntimeId;
                    neighbor.Reboot();
                    Assert.AreNotEqual(oldId, neighbor.RuntimeId);
                    otherFrame = 0;
                }
                Assert.AreEqual(LfStepStatus.Ok, neighbor.ExecuteStep(other, ++otherFrame, .02));
                Assert.AreEqual(LfStepStatus.Ok, target.ExecuteStep(driver, i, .02));
                Assert.IsTrue(target.GetFrameHash(i, out var hash));
                Assert.IsTrue(neighbor.GetFrameHash(otherFrame, out var otherHash));
                if (i == otherFrame) Assert.AreNotEqual(otherHash, hash);
                if (!reverse) hashes[i - 1] = hash;
                else Assert.AreEqual(hashes[i - 1], hash);
            }
            Assert.AreEqual(count, observed);
            Assert.AreEqual(count, neighborObserved);
        }
    }

    [TestMethod] public void PoliciesAreFrozenAndAuthorizationUsesResolvedHandles()
    {
        var options = Options();
        int seen = 0;
        options.Policy = new LfRuntimePolicy
        {
            Load = LfScriptLoadPolicy.SourceOnly,
            Modules = new[] { "@game/", "@luauflow/", "@luauflow-gen/" },
            ValidateScript = (path, data, format, hot) => format == LfScriptFormat.Source && data.Length > 0,
            Limits = new LfRuntimeLimits { MaxEntities = 1 },
            AuthorizeIntent = (id, frame, message, subject, data, asyncToken) =>
            {
                if (asyncToken && subject.HostType == (byte)LfHostType.Object) ++seen;
                return !asyncToken;
            }
        };
        using var room = LuauFlowRuntime.Create(options);
        options.Policy.Modules[0] = "@other/";
        var driver = room.RegisterDriver(room.DriverMode);
        Assert.IsTrue(room.Boot());
        Assert.AreNotEqual(0UL, room.PolicyHash);
        Assert.AreNotEqual(0UL, room.CreateEntity(LfHostType.Object, room.InternName("Agent")).Raw);
        Assert.AreEqual(0UL, room.CreateEntity(LfHostType.Object, room.InternName("Agent")).Raw);
        Assert.AreEqual(LfStepStatus.Ok, room.ExecuteStep(driver, 1, .02));
        Assert.AreEqual(1, seen);
        Assert.IsTrue(room.TryGetResourceStats(out var stats));
        Assert.AreEqual(1UL, stats.IntentDenials);
        Assert.AreEqual(1UL, stats.Entities.Rejections);
    }

    [TestMethod] public void PolicyCallbackFailureClosesFrame()
    {
        var options = Options();
        options.Policy = new LfRuntimePolicy { AuthorizeIntent = (_,_,_,_,_,_) => throw new ApplicationException() };
        using var room = LuauFlowRuntime.Create(options);
        var driver = room.RegisterDriver(room.DriverMode);
        Assert.IsTrue(room.Boot());
        room.CreateEntity(LfHostType.Object, room.InternName("Agent"));
        Assert.AreEqual(LfStepStatus.Faulted, room.ExecuteStep(driver, 1, .02));
        Assert.IsInstanceOfType<ApplicationException>(room.LastError);
        Assert.IsTrue(room.TryGetFaultInfo(out var fault));
        Assert.AreEqual(LfFaultKind.Policy, fault.Kind);
    }
    private sealed class TypedSource : ILuauFlowScriptSourceEx
    {
        public LfScriptReadResult Compiled;
        public int SourceReads;
        public bool TryRead(string path, out byte[] bytes) => throw new InvalidOperationException("Untyped fallback");
        public LfScriptReadResult Read(string path, out byte[] bytes, out LfScriptFormat format)
        {
            if (path.EndsWith(".luauc", StringComparison.Ordinal))
            {
                format = LfScriptFormat.Bytecode;
                bytes = new byte[] { 1 };
                return Compiled;
            }
            ++SourceReads;
            format = LfScriptFormat.Source;
            return Scripts.TryRead(path, out bytes) ? LfScriptReadResult.Found : LfScriptReadResult.Missing;
        }
    }

    [TestMethod] public void TypedVfsOnlyFallsBackWhenBytecodeIsMissing()
    {
        foreach (var status in new[] { LfScriptReadResult.Found, LfScriptReadResult.Missing, LfScriptReadResult.Error })
        {
            var source = new TypedSource { Compiled = status };
            var options = new LuauFlowOptions(source, "@game/agent")
            {
                Policy = new LfRuntimePolicy
                {
                    Load = LfScriptLoadPolicy.PreferVerifiedBytecode,
                    ValidateScript = (path, bytes, format, reload) => format == LfScriptFormat.Source
                }
            };
            using var runtime = LuauFlowRuntime.Create(options);
            runtime.RegisterDriver(options.Driver);
            bool expected = status == LfScriptReadResult.Missing;
            Assert.AreEqual(expected, runtime.Boot());
            Assert.AreEqual(expected, source.SourceReads != 0);
            if (expected) continue;
            Assert.IsTrue(runtime.TryGetFaultInfo(out var fault));
            Assert.AreEqual(LfFaultPhase.Boot, fault.Phase);
            Assert.IsTrue(runtime.TryGetResourceStats(out var resources));
            Assert.AreEqual(status == LfScriptReadResult.Found ? 1UL : 0UL, resources.ScriptDenials);
        }
    }
}

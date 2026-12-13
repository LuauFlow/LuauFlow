// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using LuauFlow.Runtime;
using LuauFlow.Protocol.Core;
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
        Assert.ThrowsException<InvalidOperationException>(() => LuauFlowRuntime.Create(Options()));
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
    [TestMethod] public void FailedSetupCannotUnlockNewSession()
    {
        var provider = new FailingProvider();
        var options = Options();
        options.Queries.Add(provider);
        Assert.ThrowsException<ApplicationException>(() => LuauFlowRuntime.Create(options));
        using var active = LuauFlowRuntime.Create(Options());
        provider.Captured!.Dispose();
        Assert.ThrowsException<InvalidOperationException>(() => LuauFlowRuntime.Create(Options()));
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
}

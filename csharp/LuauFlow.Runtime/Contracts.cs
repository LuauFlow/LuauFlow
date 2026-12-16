// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using LuauFlow.Protocol;

namespace LuauFlow.Runtime
{
    public enum LfRuntimeState : byte { Uninitialized, Booting, Running, DebugPaused, Faulted, Disposed = 255 }
    public enum LfStepStatus { Ok, InvalidArgument = -1, InvalidState = -2, Busy = -3, Faulted = -4, DebugPaused = -5 }
    public enum LfUnavailableReason { Faulted, Disposed, Reboot }
    public enum LfSubmitStatus
    {
        Ok = 0, InvalidArgument = -1, InvalidCapacity = -2, ForbiddenMessage = -3,
        Overflow = -4, OutOfMemory = -5, Busy = -6, InvalidFrame = -7, InvalidTicket = -8,
        InvalidProducerKey = -9, InvalidSchema = -10, SchemaHashMismatch = -11
    }
    public enum LfDestroyStatus { Ok, Invalid = -1, Busy = -2, Failed = -3 }
    public enum LuauFlowStepDriverMode : byte { EnginePlayerLoop, EcsSystemGroup, ExternalLogicFrame }
    public enum LfHostType : byte { Global, Object, Ecs, Virtual }
    public enum EntitySpawnPolicy { HostLifecycleAuto, ExternalCommandOnly }
    public enum CompletionAuthority { HostExecutor, ProjectSimulation, CoreDeterministicSim }
    [Flags] public enum LfSchemas : uint { Core = 0, Presentation = 1, Realtime = 2, Determinism = 4 }
    public enum LfQueryKind : byte { Nil, Number, Vec3, EntityId, Bool }

    [StructLayout(LayoutKind.Sequential)]
    public readonly struct LuauFlowActionTicket
    {
        public readonly ulong RuntimeId, Handle;
        public readonly uint Token;
        public readonly ushort StartEpoch, Reserved;
        public bool IsValid => RuntimeId != 0 && Token != 0;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct RngState { public ulong A, B, C, D; }

    public readonly struct LuauFlowStepDriverToken
    {
        internal readonly object? Identity;
        internal LuauFlowStepDriverToken(object identity) { Identity = identity; }
    }

    [StructLayout(LayoutKind.Explicit, Size = 24)]
    public struct LfQueryValue
    {
        [FieldOffset(0)] public LfQueryKind Kind;
        [FieldOffset(8)] public double Number;
        [FieldOffset(8)] public LfVec3f Vector;
        [FieldOffset(8)] public ulong EntityId;
        [FieldOffset(8)] public byte Boolean;
    }

    public readonly struct LfReloadResult
    {
        public readonly uint Status, Count;
        public readonly ulong MigratedEntities;
        public readonly string Diagnostic;
        internal LfReloadResult(uint status, uint count, ulong migrated, string message)
        { Status = status; Count = count; MigratedEntities = migrated; Diagnostic = message; }
    }

    public readonly ref struct LfOutboundFrame
    {
        public readonly ReadOnlySpan<byte> Bytes;
        public readonly uint FrameIndex, MessageCount;
        internal LfOutboundFrame(ReadOnlySpan<byte> bytes, uint frame, uint count)
        { Bytes = bytes; FrameIndex = frame; MessageCount = count; }
    }

    public readonly ref struct LfMessageView
    {
        public readonly ushort MessageId;
        public readonly LfHandle Target, PayloadTarget;
        public readonly ReadOnlySpan<byte> Payload;
        public readonly bool HasAsyncToken;
        public readonly uint AsyncToken;
        internal LfMessageView(ushort id, LfHandle target, LfHandle payloadTarget, ReadOnlySpan<byte> payload, bool async, uint token)
        { MessageId = id; Target = target; PayloadTarget = payloadTarget; Payload = payload; HasAsyncToken = async; AsyncToken = token; }
    }

    public interface ILuauFlowEntityLifecycle
    {
        bool BeforeDestroy(LfHandle handle);
        void AfterDestroy(LfHandle handle);
    }

    public interface ILuauFlowDispatcher
    {
        bool Dispatch(in LfMessageView message, in LuauFlowActionTicket ticket, bool hasTicket);
        void FlushFrame();
        void OnRuntimeUnavailable(ulong runtimeId, LfUnavailableReason reason);
    }

    public interface ILuauFlowScriptSource { bool TryRead(string virtualPath, out byte[] utf8Source); }
    public interface ILuauFlowQueryProvider { void RegisterQueries(LuauFlowRuntime runtime); }
    public delegate LfQueryValue LfQuery(ReadOnlySpan<LfQueryValue> args);
    public delegate void LfFrameObserver(in LfOutboundFrame frame);

    public sealed class DirectoryScriptSource : ILuauFlowScriptSource
    {
        private readonly string _root;
        public string Root => _root;
        public DirectoryScriptSource(string root) { _root = Path.GetFullPath(root); }
        public bool TryRead(string path, out byte[] bytes)
        {
            bytes = Array.Empty<byte>();
            if (!path.EndsWith(".luau", StringComparison.Ordinal) || path.Contains("..") ||
                path.Contains(":") || path.Contains("\\")) return false;
            int slash = path.IndexOf('/');
            if (slash < 1 || slash == path.Length - 1 || path[slash+1] == '/') return false;
            string dir = path.Substring(0, slash) switch
            {
                "@luauflow" => "LuauFlow", "@luauflow-gen" => "Generated", "@game" => "Game", _ => ""
            };
            if (dir.Length == 0) return false;
            string file = Path.Combine(_root, dir, path.Substring(slash + 1));
            if (!File.Exists(file)) return false;
            bytes = File.ReadAllBytes(file);
            return true;
        }
    }

    public sealed class LuauFlowOptions
    {
        public ILuauFlowScriptSource Source { get; }
        public string EntryModule { get; }
        public LuauFlowOptions(ILuauFlowScriptSource source, string entryModule)
        { Source = source ?? throw new ArgumentNullException(nameof(source)); EntryModule = entryModule; }
        public LfSchemas Schemas = LfSchemas.Realtime;
        public LuauFlowStepDriverMode Driver;
        public EntitySpawnPolicy SpawnPolicy;
        public CompletionAuthority Authority;
        public bool Deterministic;
        public ulong MatchSeed, MaxInstructions;
        public ulong? ExpectedCatalogHash;
        public uint FixedDtMs = 20;
        public uint WatchdogMs = 50;
        public uint? MaxVMMemoryMB, MaxBufferBytes;
        public LfRuntimePolicy? Policy;
        // Null preserves ABI 1 compatibility without requesting the queue extension.
        public LfRuntimeQueueConfig? QueueConfig;
        // Leave null to use the linked runtime's defaults, including earlier ABI 1 builds.
        public LfRuntimePerformanceConfig? PerformanceConfig;
        public Action<byte,string>? Log;
        public readonly List<(string Name, byte Id, uint DurationMs)> Actions = new();
        public readonly List<ILuauFlowQueryProvider> Queries = new();
        internal LuauFlowOptions Snapshot()
        {
            var value = new LuauFlowOptions(Source, EntryModule)
            {
                QueueConfig = QueueConfig?.Snapshot(),
                PerformanceConfig = PerformanceConfig?.Snapshot(),
                Policy = Policy?.Snapshot(), MaxVMMemoryMB = MaxVMMemoryMB, MaxBufferBytes = MaxBufferBytes,
                Schemas = Schemas, Driver = Driver, SpawnPolicy = SpawnPolicy, Authority = Authority,
                Deterministic = Deterministic, MatchSeed = MatchSeed, MaxInstructions = MaxInstructions,
                ExpectedCatalogHash = ExpectedCatalogHash, FixedDtMs = FixedDtMs, WatchdogMs = WatchdogMs, Log = Log
            };
            value.Actions.AddRange(Actions);
            value.Queries.AddRange(Queries);
            return value;
        }
        public static LuauFlowOptions CoreDeterministic(ILuauFlowScriptSource source, string entry, ulong seed) =>
            new LuauFlowOptions(source, entry)
            {
                Deterministic = true, MatchSeed = seed, Driver = LuauFlowStepDriverMode.ExternalLogicFrame,
                Schemas = LfSchemas.Determinism | LfSchemas.Presentation,
                SpawnPolicy = EntitySpawnPolicy.ExternalCommandOnly, Authority = CompletionAuthority.CoreDeterministicSim
            };
    }
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Runtime.InteropServices;
using LuauFlow.Protocol;

namespace LuauFlow.Runtime
{
    [Flags] public enum LfRuntimeFeatures : ulong { Policy = 1, ResourceStats = 2, TypedVfs = 4, MultiRuntime = 8,
        QueueConfig = 16, NativeMemoryStats = 32, PerformanceConfig = 64 }

    public enum LfGCMode : uint { Adaptive = 0, Fixed = 1 }

    public sealed class LfRuntimePerformanceConfig
    {
        public LfGCMode GarbageCollection = LfGCMode.Adaptive;
        public uint WatchdogClockInterval = 1;
        internal LfRuntimePerformanceConfig Snapshot() => (LfRuntimePerformanceConfig)MemberwiseClone();
    }

    public sealed class LfRuntimeQueueConfig
    {
        public uint ControlCapacity = 65536;
        public bool EnableWorkerStaging = true;
        public uint StagingShardCount = 32;
        public uint StagingRecordsPerShard = 2048;

        public static LfRuntimeQueueConfig ObjectOnly(uint controlCapacity = 65536) => new LfRuntimeQueueConfig
        {
            ControlCapacity = controlCapacity, EnableWorkerStaging = false, StagingShardCount = 0, StagingRecordsPerShard = 0
        };
        internal LfRuntimeQueueConfig Snapshot() => (LfRuntimeQueueConfig)MemberwiseClone();
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct LfRuntimeNativeMemoryStats
    {
        public ulong InboundBufferBytes, OutboundBufferBytes, ControlQueueBytes;
        public ulong WorkerShardBytes, WorkerRecordBytes, WorkerPayloadBytes;
        public ulong HandleRegistryBytes, ReservedBytes, VMBytes;
    }
    public enum LfScriptReadResult { Error = -1, Missing, Found }
    public enum LfScriptFormat : byte { Source, Bytecode }
    public enum LfScriptLoadPolicy : byte { Legacy, SourceOnly, VerifiedBytecodeOnly, PreferVerifiedBytecode }
    public enum LfResource : uint { None, Safepoints, ModuleBytes, LoadedModules, RequireDepth, Entities, Queries, Outbound, Inbound, Names, VMBytes }
    public enum LfFaultKind : uint { None, Runtime, ResourceLimit, Policy, External, Script }
    public enum LfFaultPhase : uint { Idle, Boot, Step, Dispatch, EndStep, Reload }

    public interface ILuauFlowScriptSourceEx : ILuauFlowScriptSource
    {
        LfScriptReadResult Read(string virtualPath, out byte[] bytes, out LfScriptFormat format);
    }

    public readonly struct RuntimeEntityRef
    {
        public readonly ulong RuntimeId;
        public readonly LfHandle Entity;
        public RuntimeEntityRef(ulong runtimeId, LfHandle entity) { RuntimeId = runtimeId; Entity = entity; }
    }

    public delegate bool LfModulePolicy(string importer, string requested, bool entry, bool hotReload);
    public delegate bool LfScriptValidator(string path, ReadOnlySpan<byte> data, LfScriptFormat format, bool hotReload);
    public delegate bool LfIntentAuthorizer(ulong runtimeId, uint frame, ushort messageId, LfHandle subject,
        ReadOnlySpan<byte> payload, bool hasAsyncToken);

    [StructLayout(LayoutKind.Sequential)]
    public struct LfRuntimeLimits
    {
        public ulong MaxExecutionSafepoints;
        public uint MaxModuleBytes, MaxLoadedModules, MaxRequireDepth, MaxEntities;
        public uint MaxQueriesPerStep, MaxOutboundMessagesPerStep, MaxInboundMessagesPerStep, MaxInternedNames;
    }

    public sealed class LfRuntimePolicy
    {
        // null inherits unrestricted visibility. An empty array grants nothing optional.
        public string[]? Modules, Queries;
        public ushort[]? Intents;
        public LfScriptLoadPolicy Load;
        public LfRuntimeLimits Limits;
        public bool ExternalLockstep;
        public ulong RulesHash;
        public LfModulePolicy? CheckModule;
        public LfScriptValidator? ValidateScript;
        public LfIntentAuthorizer? AuthorizeIntent;
        internal LfRuntimePolicy Snapshot()
        {
            var copy = (LfRuntimePolicy)MemberwiseClone();
            copy.Modules = (string[]?)Modules?.Clone();
            copy.Queries = (string[]?)Queries?.Clone();
            copy.Intents = (ushort[]?)Intents?.Clone();
            return copy;
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    public readonly struct LfResourceUsage
    {
        public readonly ulong Current, Peak, Rejections;
        public readonly uint FirstFrame, Reserved;
    }

    [StructLayout(LayoutKind.Sequential)]
    public readonly struct LfRuntimeResourceStats
    {
        private readonly LfResourceUsage _none;
        public readonly LfResourceUsage Safepoints, ModuleBytes, LoadedModules, RequireDepth, Entities, Queries;
        public readonly LfResourceUsage Outbound, Inbound, Names, VMBytes;
        public readonly ulong ModuleDenials, ScriptDenials, IntentDenials;
    }

    public readonly struct LfRuntimeFaultInfo
    {
        public readonly ulong RuntimeId, EntityId, Usage;
        public readonly uint FrameIndex;
        public readonly LfFaultKind Kind;
        public readonly LfFaultPhase Phase;
        public readonly LfResource Limit;
        public readonly string Module, Text;
        internal LfRuntimeFaultInfo(ulong runtimeId, ulong entityId, ulong usage, uint frame,
            LfFaultKind kind, LfFaultPhase phase, LfResource limit, string module, string text)
        {
            RuntimeId = runtimeId; EntityId = entityId; Usage = usage; FrameIndex = frame;
            Kind = kind; Phase = phase; Limit = limit; Module = module; Text = text;
        }
    }

    public sealed partial class LuauFlowRuntime
    {
        public LfRuntimeFeatures Features { get; private set; }
        public ulong PolicyHash { get; private set; }
        public bool IsCurrent(in RuntimeEntityRef entity) => entity.RuntimeId == RuntimeId &&
            entity.Entity.Raw != 0 && Resolve(entity.Entity.EntityId).Raw == entity.Entity.Raw;
        public LfDestroyStatus TryDestroy(in RuntimeEntityRef entity, byte reason = 0) =>
            IsCurrent(entity) ? TryDestroy(entity.Entity, reason) : LfDestroyStatus.Invalid;

        private bool CanInspect => IsOwner && _rt != IntPtr.Zero && !_reverse && !_transition && _depth == 0 &&
            (Features & LfRuntimeFeatures.ResourceStats) != 0;
        public bool TryGetNativeMemoryStats(out LfRuntimeNativeMemoryStats stats)
        {
            stats = default;
            return CanUse && _depth == 0 && (Features & LfRuntimeFeatures.NativeMemoryStats) != 0 &&
                Interop.Native.NativeMemoryStats(_rt, out stats);
        }
        public bool TryGetResourceStats(out LfRuntimeResourceStats stats)
        {
            stats = default;
            return CanInspect && Interop.Native.ResourceStats(_rt, out stats);
        }
        public bool TryGetFaultInfo(out LfRuntimeFaultInfo info)
        {
            info = default;
            return CanInspect && Interop.Native.FaultInfo(_rt, out info);
        }
    }
}

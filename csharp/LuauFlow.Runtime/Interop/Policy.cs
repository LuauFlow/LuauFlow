// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Runtime.InteropServices;
using LuauFlow.Protocol;
using static LuauFlow.Runtime.Interop.Native;

namespace LuauFlow.Runtime.Interop
{
    internal static partial class Native
    {
        [StructLayout(LayoutKind.Sequential)]
        internal struct LimitsC { internal uint Size, Version; internal LfRuntimeLimits Value; }
        [StructLayout(LayoutKind.Sequential)]
        internal struct PerformanceC
        {
            internal uint Size, Version, GarbageCollection, WatchdogClockInterval;
        }
        [StructLayout(LayoutKind.Sequential)]
        internal struct QueuesC
        {
            internal uint Size, Version, ControlCapacity, StagingShardCount, StagingRecordsPerShard, EnableWorkerStaging;
        }
        [StructLayout(LayoutKind.Sequential)]
        private struct MemoryC { internal uint Size, Version; internal LfRuntimeNativeMemoryStats Value; }

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_performance_config(IntPtr rt, in PerformanceC performance);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_queue_config(IntPtr rt, in QueuesC queues);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        private static extern int lf_runtime_get_native_memory_stats(IntPtr rt, IntPtr output);
        internal static unsafe bool NativeMemoryStats(IntPtr rt, out LfRuntimeNativeMemoryStats stats)
        {
            var data = new MemoryC { Size = (uint)sizeof(MemoryC), Version = 1 };
            bool ok = lf_runtime_get_native_memory_stats(rt, (IntPtr)(&data)) == 0;
            stats = data.Value;
            return ok;
        }
        [StructLayout(LayoutKind.Sequential)]
        private struct StatsC { internal uint Size, Version; internal LfRuntimeResourceStats Value; }
        [StructLayout(LayoutKind.Sequential)]
        private unsafe struct FaultC
        {
            internal uint Size, Version;
            internal ulong Id, Entity, Usage;
            internal uint Frame;
            internal LfFaultKind Kind;
            internal LfFaultPhase Phase;
            internal LfResource Resource;
            internal fixed byte Module[192], Text[384];
        }
        internal static unsafe bool ResourceStats(IntPtr rt, out LfRuntimeResourceStats stats)
        {
            var data = new StatsC { Size = (uint)sizeof(StatsC), Version = 1 };
            bool ok = lf_runtime_get_resource_stats(rt, (IntPtr)(&data)) == 0;
            stats = data.Value;
            return ok;
        }
        internal static unsafe bool FaultInfo(IntPtr rt, out LfRuntimeFaultInfo info)
        {
            var data = new FaultC { Size = (uint)sizeof(FaultC), Version = 1 };
            info = default;
            if (lf_runtime_get_fault_info(rt, (IntPtr)(&data)) != 0 || data.Kind == LfFaultKind.None) return false;
            info = new LfRuntimeFaultInfo(data.Id, data.Entity, data.Usage, data.Frame, data.Kind, data.Phase,
                data.Resource, Marshal.PtrToStringUTF8((IntPtr)data.Module)!, Marshal.PtrToStringUTF8((IntPtr)data.Text)!);
            return true;
        }
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern ulong lf_get_runtime_features();
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern ulong lf_runtime_get_policy_hash(IntPtr rt);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_limits(IntPtr rt, in LimitsC limits);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_policy_options(IntPtr rt, ulong hash, byte external);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_module_policy(IntPtr rt, IntPtr names, uint count, byte restrict, IntPtr callback);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_query_allowlist(IntPtr rt, IntPtr names, uint count);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_intent_allowlist(IntPtr rt, IntPtr ids, uint count);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_script_load_policy(IntPtr rt, byte mode);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_script_reader(IntPtr rt, IntPtr fn);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_script_validator(IntPtr rt, IntPtr fn);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_set_intent_authorizer(IntPtr rt, IntPtr fn);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_get_resource_stats(IntPtr rt, IntPtr output);
        [DllImport(Library, CallingConvention = CallingConvention.Cdecl, ExactSpelling = true)]
        internal static extern int lf_runtime_get_fault_info(IntPtr rt, IntPtr output);
    }
}

namespace LuauFlow.Runtime
{
    public sealed partial class LuauFlowRuntime
    {
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int ModuleFn(IntPtr ctx, IntPtr from, IntPtr name, byte entry, byte hot);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int ValidatorFn(IntPtr ctx, IntPtr name, IntPtr data, UIntPtr size, byte compiled, byte hot);
        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        private delegate int AuthorizerFn(IntPtr ctx, ulong runtimeId, uint frame, ushort id, ulong subject,
            IntPtr data, uint size, byte asyncToken);
        private static readonly ModuleFn ModuleCallback = Module;
        private static readonly ValidatorFn ValidateCallback = Validate;
        private static readonly AuthorizerFn AuthorizeCallback = Authorize;

        [MonoPInvokeCallback(typeof(ModuleFn))]
        private static int Module(IntPtr ctx, IntPtr from, IntPtr name, byte entry, byte hot)
        {
            var runtime = Get(ctx);
            ++_reverseDepth;
            runtime._reverse = true;
            try
            {
                return runtime._options.Policy!.CheckModule!(Marshal.PtrToStringUTF8(from)!,
                    Marshal.PtrToStringUTF8(name)!, entry != 0, hot != 0) ? 1 : 0;
            }
            catch (Exception e) { runtime.CaptureLoadException(e); return -1; }
            finally { runtime._reverse = false; --_reverseDepth; }
        }

        [MonoPInvokeCallback(typeof(ValidatorFn))]
        private static unsafe int Validate(IntPtr ctx, IntPtr name, IntPtr data, UIntPtr size, byte compiled, byte hot)
        {
            var runtime = Get(ctx);
            ++_reverseDepth;
            runtime._reverse = true;
            try
            {
                return runtime._options.Policy!.ValidateScript!(Marshal.PtrToStringUTF8(name)!,
                    new ReadOnlySpan<byte>(data.ToPointer(), checked((int)size.ToUInt64())), (LfScriptFormat)compiled,
                    hot != 0) ? 1 : 0;
            }
            catch (Exception e) { runtime.CaptureLoadException(e); return -1; }
            finally { runtime._reverse = false; --_reverseDepth; }
        }

        [MonoPInvokeCallback(typeof(AuthorizerFn))]
        private static unsafe int Authorize(IntPtr ctx, ulong runtimeId, uint frame, ushort id, ulong subject,
            IntPtr data, uint size, byte asyncToken)
        {
            var runtime = Get(ctx);
            ++_reverseDepth;
            runtime._reverse = true;
            try
            {
                return runtime._options.Policy!.AuthorizeIntent!(runtimeId, frame, id, new LfHandle { Raw = subject },
                    new ReadOnlySpan<byte>(data.ToPointer(), checked((int)size)), asyncToken != 0) ? 1 : 0;
            }
            catch (Exception e) { runtime._failure ??= e; return -1; }
            finally { runtime._reverse = false; --_reverseDepth; }
        }

        private unsafe void InstallNames(string[]? names, bool modules, IntPtr callback)
        {
            var pointers = new IntPtr[names?.Length ?? 0];
            try
            {
                for (int i = 0; i < pointers.Length; ++i)
                    pointers[i] = Marshal.StringToCoTaskMemUTF8(Text(names![i]));
                fixed (IntPtr* ptr = pointers)
                    Check(modules ? lf_runtime_set_module_policy(_rt, (IntPtr)ptr, (uint)pointers.Length,
                        (byte)(names == null ? 0 : 1), callback) :
                        lf_runtime_set_query_allowlist(_rt, (IntPtr)ptr, (uint)pointers.Length), "access rules");
            }
            finally
            {
                foreach (var p in pointers) if (p != IntPtr.Zero) Marshal.FreeCoTaskMem(p);
            }
        }

        private unsafe void InstallPolicy()
        {
            try { Features = (LfRuntimeFeatures)lf_get_runtime_features(); }
            catch (EntryPointNotFoundException) { Features = 0; }
            if (_options.PerformanceConfig is LfRuntimePerformanceConfig performance)
            {
                if ((Features & LfRuntimeFeatures.PerformanceConfig) == 0)
                    throw new NotSupportedException("Native library does not support runtime performance configuration");
                var native = new PerformanceC
                {
                    Size = (uint)sizeof(PerformanceC), Version = 1, GarbageCollection = (uint)performance.GarbageCollection,
                    WatchdogClockInterval = performance.WatchdogClockInterval
                };
                Check(lf_runtime_set_performance_config(_rt, in native), "runtime performance configuration");
            }
            if (_options.QueueConfig is LfRuntimeQueueConfig queues)
            {
                if ((Features & LfRuntimeFeatures.QueueConfig) == 0)
                    throw new NotSupportedException("Native library does not support runtime queue configuration");
                var native = new QueuesC
                {
                    Size = (uint)sizeof(QueuesC), Version = 1, ControlCapacity = queues.ControlCapacity,
                    EnableWorkerStaging = queues.EnableWorkerStaging ? 1u : 0u,
                    StagingShardCount = queues.StagingShardCount, StagingRecordsPerShard = queues.StagingRecordsPerShard
                };
                Check(lf_runtime_set_queue_config(_rt, in native), "runtime queue configuration");
            }
            var policy = _options.Policy;
            bool typed = _options.Source is ILuauFlowScriptSourceEx;
            if (typed && (Features & LfRuntimeFeatures.TypedVfs) == 0)
                throw new NotSupportedException("Native library does not support typed scripts");
            if (policy != null && (Features & LfRuntimeFeatures.Policy) == 0)
                throw new NotSupportedException("Native library does not support runtime policies");
            if ((Features & LfRuntimeFeatures.TypedVfs) != 0)
                Check(lf_runtime_set_script_reader(_rt, Marshal.GetFunctionPointerForDelegate(ReadCallback)), "VFS");
            if (policy == null) return;
            if (!typed && policy.Load >= LfScriptLoadPolicy.VerifiedBytecodeOnly)
                throw new NotSupportedException("Verified bytecode requires ILuauFlowScriptSourceEx");
            var limits = new LimitsC { Size = (uint)sizeof(LimitsC), Version = 1, Value = policy.Limits };
            Check(lf_runtime_set_limits(_rt, in limits), "limits");
            Check(lf_runtime_set_policy_options(_rt, policy.RulesHash, (byte)(policy.ExternalLockstep ? 1 : 0)), "policy");
            Check(lf_runtime_set_script_load_policy(_rt, (byte)policy.Load), "load policy");
            if (policy.Modules != null || policy.CheckModule != null)
                InstallNames(policy.Modules, true, policy.CheckModule == null ? IntPtr.Zero :
                    Marshal.GetFunctionPointerForDelegate(ModuleCallback));
            if (policy.Queries != null) InstallNames(policy.Queries, false, IntPtr.Zero);
            if (policy.Intents != null)
                fixed (ushort* ids = policy.Intents)
                    Check(lf_runtime_set_intent_allowlist(_rt, (IntPtr)ids, (uint)policy.Intents.Length), "intents");
            if (policy.ValidateScript != null)
                Check(lf_runtime_set_script_validator(_rt, Marshal.GetFunctionPointerForDelegate(ValidateCallback)), "validator");
            if (policy.AuthorizeIntent != null)
                Check(lf_runtime_set_intent_authorizer(_rt, Marshal.GetFunctionPointerForDelegate(AuthorizeCallback)), "authorizer");
        }
    }
}

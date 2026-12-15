// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Runtime.InteropServices;
using System.Threading;
using LuauFlow.Protocol;
using LuauFlow.Protocol.Core;
using static LuauFlow.Runtime.Interop.Native;

namespace LuauFlow.Runtime
{
    [StructLayout(LayoutKind.Sequential)]
    public readonly struct LfRuntimeStats
    {
        public readonly ulong VMBytes, PeakVMBytes, AllocatedBytes, AllocationFailures;
        public readonly ulong GCNanoseconds, OverflowCount, GhostDrops, NativeStepNanoseconds;
        public readonly uint FrameIndex, Reserved;
    }

    public sealed partial class LuauFlowRuntime : IDisposable
    {
        [ThreadStatic] private static bool _insideStep;
        [ThreadStatic] private static int _reverseDepth;
        private bool _registering;
        private readonly int _owner = Environment.CurrentManagedThreadId;
        private readonly ILuauFlowDispatcher?[] _dispatchers = new ILuauFlowDispatcher?[256];
        private readonly LuauFlowOptions _options;
        private readonly ProtocolSet _metadata;
        private object? _driver;
        private IntPtr _rt;
        private LfRuntimeState _state;
        private bool _restarting, _stepping, _notified, _transition, _dispose, _reboot, _hasFrame;
        private int _depth;
        private uint _lastFrame;
        public LfRuntimeState State => _state;
        public ulong RuntimeId { get; private set; }
        private ulong _acceptingReceipts;
        public bool AcceptsReceipts(ulong generation) =>
            generation != 0 && System.Threading.Volatile.Read(ref _acceptingReceipts) == generation;
        // Includes driver checks, P/Invoke for tickets and resolution, dispatch and flush.
        // Excludes the two native VM phases. Units are Stopwatch ticks.
        public long LastManagedStepTicks { get; private set; }
        public long LastDispatchTicks { get; private set; }
        private bool _missingStats;
        public bool TryGetStats(out LfRuntimeStats stats)
        {
            stats = default;
            if (!IsOwner || _depth != 0 || _reverse || _registering || _transition ||
                _rt == IntPtr.Zero || _missingStats) return false;
            try { return lf_runtime_get_stats(_rt, out stats, 72) == 0; }
            catch (EntryPointNotFoundException) { _missingStats = true; return false; }
        }
        public ulong SchemaHash => _metadata.SchemaHash;
        public ulong ActionCatalogHash { get; private set; }
        public Exception? LastError { get; private set; }
        public LuauFlowStepDriverMode DriverMode => _options.Driver;
        public EntitySpawnPolicy SpawnPolicy => _options.SpawnPolicy;
        public CompletionAuthority Authority => _options.Authority;
        public bool IsOwner => Environment.CurrentManagedThreadId == _owner;
        public static bool InRuntimeCallback => _insideStep || _reverseDepth != 0;
        // May also be queried by an executor when a spawn is refused inside a borrowed frame.
        public bool EntityLimitReached => CanUse && _options.Policy != null && _options.Policy.Limits.MaxEntities != 0 &&
            (Features & LfRuntimeFeatures.ResourceStats) != 0 && Interop.Native.ResourceStats(_rt, out var stats) &&
            stats.Entities.Current >= _options.Policy.Limits.MaxEntities;
        public bool CanUse => IsOwner && _reverseDepth == 0 && !_dispose && !_reboot && !_reverse && !_transition && _state == LfRuntimeState.Running;
        public event LfFrameObserver? Outbound;
        public event Action? OnDisposed;
        public event Action<ulong,LfUnavailableReason>? OnRuntimeUnavailable;

        private LuauFlowRuntime(LuauFlowOptions options)
        {
            _options = options;
            _metadata = new ProtocolSet(options.Schemas);
        }

        public static LuauFlowRuntime Create(LuauFlowOptions options)
        {
            if (_reverseDepth != 0) throw new InvalidOperationException("Cannot create during a native callback");
            if (options == null) throw new ArgumentNullException(nameof(options));
            bool host = (options.Driver == LuauFlowStepDriverMode.EnginePlayerLoop ||
                options.Driver == LuauFlowStepDriverMode.EcsSystemGroup) && !options.Deterministic &&
                options.Authority == CompletionAuthority.HostExecutor && options.SpawnPolicy == EntitySpawnPolicy.HostLifecycleAuto;
            bool external = options.Driver == LuauFlowStepDriverMode.ExternalLogicFrame &&
                options.SpawnPolicy == EntitySpawnPolicy.ExternalCommandOnly &&
                (options.Deterministic
                    ? options.Authority == CompletionAuthority.CoreDeterministicSim && options.FixedDtMs > 0 &&
                        (options.Schemas & LfSchemas.Realtime) == 0
                    : options.Authority == CompletionAuthority.ProjectSimulation);
            if (!host && !external) throw new ArgumentException("Invalid driver, spawn policy or completion authority");
            var runtime = new LuauFlowRuntime(options.Snapshot());
            try { runtime.Initialize(); return runtime; }
            catch
            {
                runtime.ReleaseNative();
                runtime._state = LfRuntimeState.Disposed;
                throw;
            }
        }

        private static string Text(string s) => string.IsNullOrEmpty(s) || s.IndexOf('\0') >= 0
            ? throw new ArgumentException("A nonempty UTF-8 name without NUL is required") : s;
        private static void Check(int status, string operation)
        {
            if (status != 0) throw new InvalidOperationException("LuauFlow rejected " + operation + " (" + status + ")");
        }

        private void Initialize()
        {
            if (IntPtr.Size != 8 || lf_get_abi_version() != 1 || Marshal.SizeOf<Config>() != 80 ||
                Marshal.SizeOf<LuauFlowActionTicket>() != 24 || Marshal.SizeOf<LfQueryValue>() != 24)
                throw new PlatformNotSupportedException("LuauFlow ABI mismatch");
            PolicyHash = 0;
            _notified = _hasFrame = false;
            LastDispatchTicks = LastManagedStepTicks = 0;
            _state = LfRuntimeState.Uninitialized;
            RuntimeId = ActionCatalogHash = 0;
            _failure = LastError = null;
            lf_runtime_config_init(out var config);
            config.ReadScript = Marshal.GetFunctionPointerForDelegate(ReadCallback);
            config.Log = Marshal.GetFunctionPointerForDelegate(Logger);
            config.UserData = Root(this);
            config.Deterministic = (byte)(_options.Deterministic ? 1 : 0);
            config.NativeCodegen = 0;
            config.WatchdogMs = _options.WatchdogMs;
            if (_options.MaxVMMemoryMB.HasValue) config.MemoryMB = _options.MaxVMMemoryMB.Value;
            if (_options.MaxBufferBytes.HasValue) config.MaxBytes = _options.MaxBufferBytes.Value;
            config.EntryModule = Marshal.StringToCoTaskMemUTF8(Text(_options.EntryModule));
            try { _rt = lf_runtime_create(in config); }
            finally { Marshal.FreeCoTaskMem(config.EntryModule); }
            if (_rt == IntPtr.Zero) throw new OutOfMemoryException();
            InstallPolicy();
            Check(lf_runtime_register_script_root(_rt, "game", "Scripts/Game"), "script root");
            Check(lf_runtime_register_core_schemas(_rt, (uint)_options.Schemas), "schemas");
            Check(lf_runtime_configure_determinism(_rt, _options.MatchSeed, _options.MaxInstructions), "seed");
            Check(lf_runtime_configure_deterministic_sim(_rt, (byte)(Authority == CompletionAuthority.CoreDeterministicSim ? 1 : 0)), "sim");
            foreach (var action in _options.Actions)
                Check(lf_runtime_register_action(_rt, Text(action.Name), action.Id, action.DurationMs), "action " + action.Name);
            Check(lf_runtime_finalize_schemas(_rt, out ulong hash), "schema freeze");
            if (hash != SchemaHash) throw new InvalidOperationException("Combined schema hash mismatch");
            _registering = true;
            try { foreach (var provider in _options.Queries) provider.RegisterQueries(this); }
            finally { _registering = false; }
            foreach (var query in _directQueries) InstallQuery(query);
        }

        public void RequireOwner()
        {
            if (_reverseDepth != 0 || !IsOwner || _registering || _reverse || _transition || _rt == IntPtr.Zero)
                throw new InvalidOperationException("Invalid owner or reverse callback reentry");
        }

        public LuauFlowStepDriverToken RegisterDriver(LuauFlowStepDriverMode mode)
        {
            RequireOwner();
            if (_state != LfRuntimeState.Uninitialized || mode != DriverMode || _driver != null)
                throw new InvalidOperationException("The session requires one matching pre-boot driver");
            return new LuauFlowStepDriverToken(_driver = new object());
        }

        public void RegisterDispatcher(LfHostType type, ILuauFlowDispatcher dispatcher)
        {
            RequireOwner();
            if (_stepping || dispatcher == null || _dispatchers[(byte)type] != null ||
                (type == LfHostType.Ecs && DriverMode != LuauFlowStepDriverMode.EcsSystemGroup))
                throw new InvalidOperationException("Incompatible or duplicate host");
            _dispatchers[(byte)type] = dispatcher;
        }

        public bool Boot()
        {
            RequireOwner();
            if (_driver == null || _state != LfRuntimeState.Uninitialized) throw new InvalidOperationException("Invalid Boot");
            ++_depth;
            _state = LfRuntimeState.Booting;
            try
            {
                int status = lf_runtime_boot(_rt);
                RuntimeId = lf_runtime_get_id(_rt);
                _state = (LfRuntimeState)lf_runtime_get_state(_rt);
                ActionCatalogHash = lf_runtime_get_action_catalog_hash(_rt);
                if ((Features & LfRuntimeFeatures.Policy) != 0)
                    PolicyHash = lf_runtime_get_policy_hash(_rt);
                if (status != 0) _failure ??= new InvalidOperationException("Native Boot failed");
                if (_options.ExpectedCatalogHash.HasValue && ActionCatalogHash != _options.ExpectedCatalogHash.Value)
                    _failure ??= new InvalidOperationException("Action catalog hash mismatch");
            }
            finally { FinishCall(); }
            if (_state == LfRuntimeState.Running)
                System.Threading.Volatile.Write(ref _acceptingReceipts, RuntimeId);
            return _state == LfRuntimeState.Running;
        }

        public uint InternName(string name)
        {
            RequireOwner();
            return lf_intern_name(_rt, Text(name));
        }

        public LfHandle CreateEntity(LfHostType type, uint script, uint flags = 0, ulong userData = 0, uint seed = 0)
        {
            if (!CanUse) return default;
            ++_depth;
            try { return new LfHandle { Raw = lf_entity_create_seeded(_rt, (byte)type, script, flags, userData, seed) }; }
            finally { FinishCall(); }
        }

        public LfDestroyStatus TryDestroy(LfHandle handle, byte reason = 0)
        {
            if (!CanUse) return LfDestroyStatus.Busy;
            ++_depth;
            try
            {
                if (handle.Raw == 0 || Resolve(handle.EntityId).Raw != handle.Raw) return LfDestroyStatus.Invalid;
                var host = _dispatchers[handle.HostType] as ILuauFlowEntityLifecycle;
                if (host != null && !host.BeforeDestroy(handle)) return LfDestroyStatus.Busy;
                var status = (LfDestroyStatus)lf_entity_try_destroy(_rt, handle.Raw, reason);
                if (status == LfDestroyStatus.Ok) host?.AfterDestroy(handle);
                else if (host != null) _failure ??= new InvalidOperationException("Native destruction failed after unbinding");
                return status;
            }
            catch (Exception e) { _failure ??= e; return LfDestroyStatus.Failed; }
            finally { FinishCall(); }
        }

        public LfHandle Resolve(ulong id) => CanUse && lf_handle_resolve_by_id(_rt, id, out ulong raw) == 0
            ? new LfHandle { Raw = raw } : default;

        public LfSubmitStatus SubmitActionDone(in LuauFlowActionTicket ticket, ActionResult result)
        {
            if (!CanUse || Authority == CompletionAuthority.CoreDeterministicSim) return LfSubmitStatus.Busy;
            if (ticket.RuntimeId != RuntimeId) return LfSubmitStatus.InvalidTicket;
            ++_depth;
            try { return (LfSubmitStatus)lf_submit_action_done(_rt, in ticket, (byte)result); }
            finally { FinishCall(); }
        }

        public LfSubmitStatus WriteInbound(ushort id, LfHandle target, ReadOnlySpan<byte> payload, ulong producer = 0, uint sequence = 0)
        {
            if (!CanUse) return LfSubmitStatus.Busy;
            if (_options.Deterministic && (producer == 0 || sequence == 0)) return LfSubmitStatus.InvalidArgument;
            ++_depth;
            try { return (LfSubmitStatus)Write(_rt, id, target.Raw, payload, producer, sequence); }
            finally { FinishCall(); }
        }

        public bool SetPositionFixed(LfHandle h, long x, long y, long z) =>
            CanUse && lf_runtime_set_position_fixed(_rt, h.Raw, x, y, z) == 0;
        public bool GetPositionFixed(LfHandle h, out long x, out long y, out long z)
        {
            x = y = z = 0;
            return CanUse && lf_runtime_get_position_fixed(_rt, h.Raw, out x, out y, out z) == 0;
        }
        public bool GetFrameHash(uint frame, out ulong hash)
        {
            hash = 0;
            return CanUse && lf_runtime_get_frame_hash(_rt, frame, out hash) == 0;
        }
        public bool GetRngState(ulong entityId, out RngState value)
        {
            value = default;
            return CanUse && (entityId == 0 ? lf_runtime_get_global_rng_state(_rt, out value) :
                lf_runtime_get_entity_rng_state(_rt, entityId, out value)) == 0;
        }
        public bool SetRngState(ulong entityId, in RngState value) =>
            CanUse && (entityId == 0 ? lf_runtime_set_global_rng_state(_rt, value) :
                lf_runtime_set_entity_rng_state(_rt, entityId, value)) == 0;

        public LfReloadResult HotReload(params string[] modules)
        {
            RequireOwner();
            if (_stepping || !CanUse) return new LfReloadResult(2, 0, 0, "Busy");
            foreach (var module in modules) Text(module);
            ++_depth;
            _reloading = true;
            try
            {
                var result = Reload(_rt, modules);
                if (_reloadError == null) return result;
                return new LfReloadResult(result.Status == 0 ? 2u : result.Status, result.Count,
                    result.MigratedEntities, _reloadError.Message);
            }
            finally { _reloadError = null; _reloading = false; FinishCall(); }
        }

        public LfStepStatus ExecuteStep(in LuauFlowStepDriverToken token, uint frame, double deltaTime)
        {
            long started = System.Diagnostics.Stopwatch.GetTimestamp();
            if (_insideStep || _reverseDepth != 0 || !IsOwner || _reverse || _stepping || _transition || _depth != 0) return LfStepStatus.Busy;
            if (!CanUse || _driver == null || token.Identity != _driver) return LfStepStatus.InvalidState;
            if ((_hasFrame && unchecked((int)(frame - _lastFrame)) <= 0) ||
                (_options.Deterministic && deltaTime != _options.FixedDtMs / 1000.0)) return LfStepStatus.InvalidArgument;
            ulong generation = RuntimeId;
            long managed = 0;
            _insideStep = _stepping = true;
            ++_depth;
            LfStepStatus status = LfStepStatus.Faulted;
            try
            {
                managed = System.Diagnostics.Stopwatch.GetTimestamp() - started;
                status = (LfStepStatus)lf_runtime_begin_step(_rt, deltaTime, frame);
                if (status == LfStepStatus.Ok)
                {
                    try
                    {
                        started = System.Diagnostics.Stopwatch.GetTimestamp();
                        _hasFrame = true;
                        _lastFrame = frame;
                        if (_failure == null && !_dispose && !_reboot) Dispatch(frame);
                    }
                    finally
                    {
                        LastDispatchTicks = System.Diagnostics.Stopwatch.GetTimestamp() - started;
                        managed += LastDispatchTicks;
                        lf_runtime_end_step(_rt);
                        started = System.Diagnostics.Stopwatch.GetTimestamp();
                    }
                    if (_failure == null && !_dispose && !_reboot && lf_runtime_get_state(_rt) == (byte)LfRuntimeState.Running)
                        foreach (var dispatcher in _dispatchers) dispatcher?.FlushFrame();
                }
                else started = System.Diagnostics.Stopwatch.GetTimestamp();
                if (status == LfStepStatus.DebugPaused) _failure = new NotSupportedException("Debugger disabled");
            }
            catch (Exception error) { _failure ??= error; status = LfStepStatus.Faulted; }
            finally
            {
                _stepping = false;
                if (_failure != null || lf_runtime_get_state(_rt) == (byte)LfRuntimeState.Faulted)
                    status = LfStepStatus.Faulted;
                try { FinishCall(); }
                finally { _insideStep = false; }
                if (generation == RuntimeId)
                    LastManagedStepTicks = managed + System.Diagnostics.Stopwatch.GetTimestamp() - started;
            }
            return _state == LfRuntimeState.Faulted ? LfStepStatus.Faulted : status;
        }

        private void Dispatch(uint frame)
        {
            if (lf_outbound_view(_rt, out var slice) != 0 || slice.Size > slice.Capacity ||
                !LfBufferReader.TryOpen(slice.Bytes, (int)slice.Size, LfBufferDir.Outbound, _metadata,
                    out var reader, out _, slice.Count) || reader.Header.FrameIndex != frame)
                throw new InvalidOperationException("Invalid outbound frame");
            var view = new LfOutboundFrame(slice.Bytes, frame, slice.Count);
            Outbound?.Invoke(in view);
            uint index = 0;
            while (!_dispose && !_reboot && _failure == null && reader.TryReadNext(out var header, out var bytes))
            {
                int acquired = lf_acquire_action_ticket(_rt, index++, out var ticket);
                if (acquired != 0 && acquired != 1) continue;
                // An issued ticket already contains the exact, generation-checked native handle.
                var target = acquired == 0 ? new LfHandle { Raw = ticket.Handle } : Resolve(header.Target.EntityId);
                if (target.Raw == 0 && header.Target.Raw != 0) continue;
                _metadata.TryGetMessageMeta(header.MessageId, out var meta);
                var id = ProtocolSet.PayloadEntity(header.MessageId, bytes);
                var payloadTarget = id == 0 ? default : Resolve(id);
                uint token = meta.HasAsyncToken ? System.Buffers.Binary.BinaryPrimitives.ReadUInt32LittleEndian(bytes.Slice(meta.TokenOffset)) : 0;
                var msg = new LfMessageView(header.MessageId, target, payloadTarget, bytes, meta.HasAsyncToken, token);
                bool accepted = (id == 0 || payloadTarget.Raw != 0) &&
                    _dispatchers[target.HostType]?.Dispatch(in msg, in ticket, acquired == 0) == true;
                if (!accepted && acquired == 0) SubmitActionDone(in ticket, ActionResult.Failed);
            }
        }

        private void FinishCall()
        {
            if (--_depth != 0) return;
            _state = (LfRuntimeState)lf_runtime_get_state(_rt);
            if (_failure != null || _state == LfRuntimeState.Faulted)
            {
                _transition = true;
                LastError = _failure;
                if (_state != LfRuntimeState.Faulted) lf_runtime_fault_external(_rt, "Managed host error");
                _failure = null;
                _state = LfRuntimeState.Faulted;
                Notify(LfUnavailableReason.Faulted);
                _transition = false;
            }
            ProcessDeferred();
        }

        public void Fault(Exception error)
        {
            if (!IsOwner || _registering || _transition || _state == LfRuntimeState.Disposed) return;
            _failure ??= error;
            if (_depth == 0 && !_reverse) { ++_depth; FinishCall(); }
        }

        private void Notify(LfUnavailableReason reason)
        {
            if (_notified) return;
            _notified = true;
            System.Threading.Volatile.Write(ref _acceptingReceipts, 0);
            foreach (var host in _dispatchers)
            {
                try { host?.OnRuntimeUnavailable(RuntimeId, reason); }
                catch (Exception e) { LastError ??= e; }
            }
            if (OnRuntimeUnavailable == null) return;
            foreach (Action<ulong,LfUnavailableReason> handler in OnRuntimeUnavailable.GetInvocationList())
            {
                try { handler(RuntimeId, reason); }
                catch (Exception e) { LastError ??= e; }
            }
        }

        private void ReleaseNative()
        {
            if (_rt != IntPtr.Zero) lf_runtime_destroy(_rt);
            _rt = IntPtr.Zero;
            foreach (var handle in _roots) handle.Free();
            _roots.Clear();
        }

        public void Dispose()
        {
            if ((_reverseDepth != 0 && !_reverse) || !IsOwner || _registering) throw new InvalidOperationException("Cannot dispose on this thread or during registration");
            if (_state == LfRuntimeState.Disposed) return;
            _dispose = true;
            ProcessDeferred();
        }

        public void Reboot()
        {
            if ((_reverseDepth != 0 && !_reverse) || !IsOwner || _registering || _state == LfRuntimeState.Disposed || _driver == null)
                throw new InvalidOperationException("Reboot requires an owner and driver");
            if (_transition || _restarting) return;
            _reboot = true;
            ProcessDeferred();
        }

        private void ProcessDeferred()
        {
            if (_depth != 0 || _reverse || _transition || (!_dispose && !_reboot)) return;
            _transition = true;
            Notify(_dispose ? LfUnavailableReason.Disposed : LfUnavailableReason.Reboot);
            ReleaseNative();
            _transition = _reboot = false;
            if (!_dispose)
            {
                _restarting = true;
                try { Initialize(); Boot(); return; }
                catch (Exception error) { LastError = error; ReleaseNative(); }
                finally { _restarting = false; }
            }
            _state = LfRuntimeState.Disposed;
            if (OnDisposed != null)
                foreach (Action handler in OnDisposed.GetInvocationList())
                    try { handler(); } catch (Exception e) { LastError ??= e; }
        }
    }
}

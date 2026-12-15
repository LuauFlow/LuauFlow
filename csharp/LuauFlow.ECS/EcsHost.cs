// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Collections.Generic;
using LuauFlow.Protocol;
using LuauFlow.Protocol.Core;
using LuauFlow.Runtime;

namespace LuauFlow.ECS
{
    public readonly struct EcsEntityKey : IEquatable<EcsEntityKey>
    {
        public readonly int Index, Version;
        public EcsEntityKey(int index, int version) { Index = index; Version = version; }
        public bool Equals(EcsEntityKey other) => Index == other.Index && Version == other.Version;
        public override bool Equals(object? other) => other is EcsEntityKey key && Equals(key);
        public override int GetHashCode() => unchecked(Index * 397 ^ Version);
    }

    public readonly struct EcsReceiptCandidate
    {
        public readonly EcsEntityKey Key;
        public readonly LuauFlowActionTicket Ticket;
        public readonly ActionResult Result;
        public EcsReceiptCandidate(EcsEntityKey key, LuauFlowActionTicket ticket, ActionResult result)
        { Key = key; Ticket = ticket; Result = result; }
    }

    public interface IEcsEntityKeyMap
    {
        bool IsAlive(EcsEntityKey key);
        bool TryBind(EcsEntityKey key, LfHandle handle);
        bool TryResolve(EcsEntityKey key, out LfHandle handle);
        void Unbind(EcsEntityKey key, LfHandle handle);
    }

    public interface IEcsIntentBatchExecutor
    {
        void GetSupportedIntents(List<ushort> ids);
        bool TryEnqueue(EcsEntityKey key, uint order, in LfMessageView msg, in LuauFlowActionTicket ticket, bool hasTicket);
        void FlushFrame();
        void OnEntitiesUnbinding(ReadOnlySpan<EcsEntityKey> keys);
    }

    public interface IEcsReceiptStaging
    {
        bool TrySubmit(in EcsReceiptCandidate candidate);
        bool TryPop(out EcsReceiptCandidate candidate);
    }

    // Fixed-size multi-producer ring. A full queue leaves ownership with the producer for retry.
    public sealed class EcsReceiptStaging : IEcsReceiptStaging
    {
        private readonly EcsReceiptCandidate[] _queue;
        private int _first, _count;
        private LuauFlowRuntime? _owner;
        private bool _closed;
        internal void Attach(LuauFlowRuntime? owner, bool closed)
        {
            lock (_queue) { _owner = owner; _closed = closed; }
        }
        public EcsReceiptStaging(int capacity = 4096)
        {
            if (capacity < 1) throw new ArgumentOutOfRangeException(nameof(capacity));
            _queue = new EcsReceiptCandidate[capacity];
        }
        public bool TrySubmit(in EcsReceiptCandidate candidate)
        {
            lock (_queue)
            {
                if (_closed || (_owner != null && !_owner.AcceptsReceipts(candidate.Ticket.RuntimeId)) || _count == _queue.Length) return false;
                _queue[(_first+_count++) % _queue.Length] = candidate;
                return true;
            }
        }
        public bool TryPop(out EcsReceiptCandidate candidate)
        {
            lock (_queue)
            {
                candidate = default;
                if (_count == 0) return false;
                candidate = _queue[_first];
                _first = (_first+1) % _queue.Length;
                --_count;
                return true;
            }
        }
    }

    public sealed class LuauFlowEcsHost : ILuauFlowDispatcher, ILuauFlowEntityLifecycle
    {
        private struct Binding
        {
            public EcsEntityKey Key;
            public LfHandle Handle;
            public int ExecutorIndex;
            public bool Pending, Removing, Requested;
        }
        private Binding[] _slots = new Binding[64];
        private readonly LuauFlowRuntime _runtime;
        private readonly IEcsEntityKeyMap _map;
        private static readonly System.Runtime.CompilerServices.ConditionalWeakTable<IEcsEntityKeyMap, HashSet<EcsEntityKey>>
            Reservations = new();
        private readonly HashSet<EcsEntityKey> _reserved;
        private readonly List<(IEcsIntentBatchExecutor Executor, HashSet<ushort> Intents)> _executors = new();
        private static readonly System.Runtime.CompilerServices.ConditionalWeakTable<IEcsReceiptStaging, LuauFlowEcsHost>
            StagingOwners = new();
        public IEcsReceiptStaging Staging { get; }
        private uint _order;
        public LuauFlowEcsHost(LuauFlowRuntime runtime, IEcsEntityKeyMap map,
            IEcsIntentBatchExecutor executor, IEcsReceiptStaging? staging = null)
        {
            _runtime = runtime;
            _map = map;
            _reserved = Reservations.GetValue(map, _ => new HashSet<EcsEntityKey>());
            Staging = staging ?? new EcsReceiptStaging();
            lock (StagingOwners)
            {
                if (StagingOwners.TryGetValue(Staging, out _))
                    throw new InvalidOperationException("Receipt staging already belongs to another host");
                StagingOwners.Add(Staging, this);
                if (Staging is EcsReceiptStaging queue) queue.Attach(runtime, false);
            }
            try
            {
                RegisterExecutor(executor);
                runtime.RegisterDispatcher(LfHostType.Ecs, this);
                runtime.OnDisposed += ReleaseStaging;
            }
            catch { DetachStaging(false); throw; }
        }

        private void ReleaseStaging() => DetachStaging(true);
        private void DetachStaging(bool closed)
        {
            if (Staging is EcsReceiptStaging queue) queue.Attach(null, closed);
            _runtime.OnDisposed -= ReleaseStaging;
            StagingOwners.Remove(Staging);
        }

        public int RegisterExecutor(IEcsIntentBatchExecutor executor)
        {
            _runtime.RequireOwner();
            if (_runtime.State != LfRuntimeState.Uninitialized) throw new InvalidOperationException("Executor set frozen");
            var supported = new List<ushort>();
            executor.GetSupportedIntents(supported);
            var set = new HashSet<ushort>(supported);
            if (set.Count != supported.Count) throw new ArgumentException("Duplicate intent");
            _executors.Add((executor, set));
            return _executors.Count - 1;
        }

        public LfHandle Spawn(EcsEntityKey key, uint script, uint flags = 0, int executorIndex = 0)
        {
            _runtime.RequireOwner();
            if ((uint)executorIndex >= _executors.Count) throw new ArgumentOutOfRangeException(nameof(executorIndex));
            // Reserve before the first user callback. A second runtime can have the same numeric handle.
            lock (_reserved) if (!_reserved.Add(key)) return default;
            try { return SpawnReserved(key, script, flags, executorIndex); }
            finally { lock (_reserved) _reserved.Remove(key); }
        }

        private LfHandle SpawnReserved(EcsEntityKey key, uint script, uint flags, int executorIndex)
        {
            var id = _runtime.RuntimeId;
            if (!_map.IsAlive(key) || _map.TryResolve(key, out _) || id != _runtime.RuntimeId || !_runtime.CanUse)
                return default;
            var handle = _runtime.CreateEntity(LfHostType.Ecs, script, flags);
            if (handle.Raw == 0) return default;
            if (handle.Slot >= _slots.Length) Array.Resize(ref _slots, Math.Max(_slots.Length * 2, (int)handle.Slot+1));
            // Make the tentative binding visible to destruction and reboot callbacks. The map
            // can call back into the runtime, including spawning a replacement in the same slot.
            _slots[handle.Slot] = new Binding { Key = key, Handle = handle, ExecutorIndex = executorIndex, Pending = true };
            bool committed = false;
            try
            {
                if (!_map.TryBind(key, handle) || id != _runtime.RuntimeId || !_runtime.CanUse || !Bound(handle))
                    return default;
                _slots[handle.Slot].Pending = false;
                committed = true;
                return handle;
            }
            finally
            {
                if (!committed)
                {
                    if (id == _runtime.RuntimeId && Bound(handle)) _runtime.TryDestroy(handle);
                    else if (_map.TryResolve(key, out var leftover) && leftover.Raw == handle.Raw)
                        _map.Unbind(key, handle);
                }
            }
        }

        public int SpawnBatch(ReadOnlySpan<EcsEntityKey> keys, uint script, Span<LfHandle> results, int executorIndex = 0)
        {
            if (results.Length < keys.Length) throw new ArgumentException("Insufficient output space");
            ulong generation = _runtime.RuntimeId;
            int spawned = 0;
            for (int i = 0; i < keys.Length; ++i)
            {
                results[i] = Spawn(keys[i], script, 0, executorIndex);
                if (_runtime.RuntimeId != generation || !_runtime.CanUse)
                {
                    results.Slice(0, keys.Length).Clear();
                    return 0;
                }
                if (results[i].Raw != 0) ++spawned;
            }
            return spawned;
        }

        private bool Bound(LfHandle h) => h.Raw != 0 && h.Slot < _slots.Length && _slots[h.Slot].Handle.Raw == h.Raw;
        private bool Matches(LfHandle h, EcsEntityKey key) => Bound(h) && !_slots[h.Slot].Pending &&
            !_slots[h.Slot].Removing && _slots[h.Slot].Key.Equals(key);

        private bool Live(LfHandle handle, EcsEntityKey key)
        {
            ulong generation = _runtime.RuntimeId;
            return Matches(handle, key) && _map.IsAlive(key) && _map.TryResolve(key, out var current) &&
                current.Raw == handle.Raw && generation == _runtime.RuntimeId && Matches(handle, key);
        }

        public bool Destroy(EcsEntityKey key, LfHandle h, byte reason = 0)
        {
            _runtime.RequireOwner();
            return Bound(h) && _slots[h.Slot].Key.Equals(key) && _runtime.TryDestroy(h, reason) == LfDestroyStatus.Ok;
        }

        public int DestroyBatch(ReadOnlySpan<LfHandle> handles, byte reason = 0)
        {
            _runtime.RequireOwner();
            int count = 0;
            foreach (var h in handles)
                if (Bound(h) && Destroy(_slots[h.Slot].Key, h, reason)) ++count;
            return count;
        }

        public bool BeforeDestroy(LfHandle handle)
        {
            if (!Bound(handle)) return true;
            ref var record = ref _slots[handle.Slot];
            if (record.Removing) return false;
            record.Removing = true;
            if (record.Pending) return true;
            Span<EcsEntityKey> keys = stackalloc EcsEntityKey[1];
            keys[0] = record.Key;
            _executors[record.ExecutorIndex].Executor.OnEntitiesUnbinding(keys);
            return true;
        }

        public void AfterDestroy(LfHandle handle)
        {
            if (!Bound(handle)) return;
            var key = _slots[handle.Slot].Key;
            _slots[handle.Slot] = default;
            bool reserved;
            lock (_reserved) reserved = _reserved.Add(key);
            try { _map.Unbind(key, handle); }
            finally { if (reserved) lock (_reserved) _reserved.Remove(key); }
        }

        public bool Dispatch(in LfMessageView msg, in LuauFlowActionTicket ticket, bool hasTicket)
        {
            if (!Bound(msg.Target)) return false;
            if (!Live(msg.Target, _slots[msg.Target.Slot].Key)) return false;
            ref var record = ref _slots[msg.Target.Slot];
            var route = _executors[record.ExecutorIndex];
            bool despawn = msg.MessageId == RequestDespawn.MessageId;
            bool control = despawn || msg.MessageId == CancelAction.MessageId ||
                msg.MessageId == Protocol.CoreRealtime.StopMove.MessageId || msg.MessageId == Protocol.CoreDeterminism.StopMoveFixed.MessageId;
            if (despawn && record.Requested) return true;
            if (!control && !route.Intents.Contains(msg.MessageId)) return false;
            bool accepted = route.Executor.TryEnqueue(record.Key, _order++, in msg, in ticket, hasTicket);
            if (control && !accepted) throw new InvalidOperationException("ECS control queue rejected a lifecycle command");
            if (despawn && Bound(msg.Target)) _slots[msg.Target.Slot].Requested = true;
            return accepted;
        }

        public void FlushFrame()
        {
            _order = 0;
            foreach (var route in _executors) route.Executor.FlushFrame();
        }
        public bool Submit(in EcsReceiptCandidate receipt)
        {
            _runtime.RequireOwner();
            return receipt.Ticket.RuntimeId == _runtime.RuntimeId && Live(new LfHandle { Raw = receipt.Ticket.Handle }, receipt.Key) &&
                _runtime.SubmitActionDone(receipt.Ticket, receipt.Result) == LfSubmitStatus.Ok;
        }
        public int Drain()
        {
            _runtime.RequireOwner();
            int accepted = 0;
            while (Staging.TryPop(out var receipt)) if (Submit(receipt)) ++accepted;
            return accepted;
        }

        public void OnRuntimeUnavailable(ulong runtimeId, LfUnavailableReason reason)
        {
            Exception? failure = null;
            foreach (var b in _slots)
            {
                if (b.Handle.Raw == 0) continue;
                try { BeforeDestroy(b.Handle); }
                catch (Exception e) { failure ??= e; }
                try { AfterDestroy(b.Handle); }
                catch (Exception e) { failure ??= e; }
            }
            while (Staging.TryPop(out _)) { }
            _order = 0;
            if (failure != null) throw failure;
        }
    }
}

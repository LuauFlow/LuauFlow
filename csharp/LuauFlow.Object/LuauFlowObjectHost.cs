// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Buffers;
using System.Collections.Generic;
using System.Collections.Concurrent;
using LuauFlow.Protocol;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreRealtime;
using LuauFlow.Protocol.CoreDeterminism;
using LuauFlow.Runtime;

namespace LuauFlow.Object
{
    public sealed class LuauFlowEntityLimitException : InvalidOperationException
    {
        public LuauFlowEntityLimitException() : base("Runtime entity limit reached") { }
    }

    public interface ILuauFlowBindingOwner
    {
        bool AcceptsRuntime(LuauFlowRuntime runtime);
    }

    public interface ILuauFlowObjectBinding
    {
        string Script { get; }
        uint SpawnFlags { get; }
        void CollectExecutors(List<ILuauFlowIntentExecutor> executors);
        void OnBound(LfHandle handle);
        void OnUnbound(LfHandle handle);
    }

    public interface ILuauFlowIntentExecutor
    {
        void GetSupportedIntents(List<ushort> outIntents);
        bool Execute(ulong logicalHandle, ILuauFlowObjectBinding? binding, in LfMessageView msg,
            in LuauFlowActionTicket ticket, bool hasTicket);
        void CancelAction(ulong logicalHandle, ILuauFlowObjectBinding? binding, uint token);
        void OnEntityUnbinding(ulong logicalHandle, ILuauFlowObjectBinding? binding);
        void HandleRequestDespawn(ulong logicalHandle, ILuauFlowObjectBinding? binding, byte reason);
    }

    public sealed class LuauFlowObjectHost : ILuauFlowDispatcher, ILuauFlowEntityLifecycle
    {
        private sealed class Record
        {
            internal ulong Attachment;
            public LfHandle Handle;
            public ILuauFlowObjectBinding? Shell;
            public readonly ILuauFlowIntentExecutor[] Executors;
            private readonly ushort[] _ids;
            private readonly int[] _routes;
            private readonly int _count;
            public ILuauFlowIntentExecutor? Active;
            public uint Token;
            public bool Moving, Removing, Requested;

            internal Record(List<ILuauFlowIntentExecutor> executors)
            {
                Executors = executors.ToArray();
                var table = new SortedDictionary<ushort,int>();
                var ids = new List<ushort>();
                for (int i = 0; i < Executors.Length; ++i)
                {
                    ids.Clear();
                    Executors[i].GetSupportedIntents(ids);
                    foreach (ushort id in ids)
                        if (!table.TryAdd(id, i)) throw new ArgumentException("Duplicate intent " + id);
                }
                _count = table.Count;
                _ids = ArrayPool<ushort>.Shared.Rent(_count);
                _routes = ArrayPool<int>.Shared.Rent(_count);
                int n = 0;
                foreach (var route in table) { _ids[n] = route.Key; _routes[n++] = route.Value; }
            }
            internal ILuauFlowIntentExecutor? Find(ushort id)
            {
                int index = Array.BinarySearch(_ids, 0, _count, id);
                return index < 0 ? null : Executors[_routes[index]];
            }
            internal void Release()
            {
                ArrayPool<ushort>.Shared.Return(_ids);
                ArrayPool<int>.Shared.Return(_routes);
                var shell = Shell;
                Shell = null;
                if (shell != null) { Owners.Remove(shell); shell.OnUnbound(Handle); }
            }
        }

        private Record?[] _slots = new Record?[64];
        private readonly LuauFlowRuntime _runtime;
        private readonly ConcurrentQueue<(LuauFlowActionTicket Ticket, ActionResult Result)> _staged = new();

        public void EnqueueCompletion(in LuauFlowActionTicket ticket, ActionResult result)
        {
            lock (_staged) if (_runtime.AcceptsReceipts(ticket.RuntimeId)) _staged.Enqueue((ticket, result));
        }
        public int Drain()
        {
            _runtime.RequireOwner();
            int count = 0;
            while (_staged.TryDequeue(out var item))
                if (Submit(item.Ticket, item.Result) == LfSubmitStatus.Ok) ++count;
            return count;
        }
        private bool External => _runtime.SpawnPolicy == EntitySpawnPolicy.ExternalCommandOnly;
        public LuauFlowObjectHost(LuauFlowRuntime runtime)
        {
            _runtime = runtime;
            runtime.RegisterDispatcher(LfHostType.Object, this);
        }

        public LfHandle Bind(ILuauFlowObjectBinding binding)
        {
            _runtime.RequireOwner();
            if (External) throw new InvalidOperationException("Use SpawnLogical and AttachVisual");
            var generation = _runtime.RuntimeId;
            Claim(binding);
            try
            {
                var executors = new List<ILuauFlowIntentExecutor>();
                binding.CollectExecutors(executors);
                return Spawn(binding.Script, binding.SpawnFlags, 0, executors, binding, generation);
            }
            catch
            {
                if (Owners.TryGetValue(binding, out var owner) && ReferenceEquals(owner, this) &&
                    !Array.Exists(_slots, entry => ReferenceEquals(entry?.Shell, binding)))
                    Owners.Remove(binding);
                throw;
            }
        }

        public LfHandle SpawnLogical(string script, uint flags, uint seed, List<ILuauFlowIntentExecutor> executors)
        {
            _runtime.RequireOwner();
            if (!External) throw new InvalidOperationException("Use Bind for host lifecycle entities");
            return Spawn(script, flags, seed, executors, null, _runtime.RuntimeId);
        }

        // Identity, never value equality. Hold the reservation through all user callbacks.
        private static readonly System.Runtime.CompilerServices.ConditionalWeakTable<ILuauFlowObjectBinding, LuauFlowObjectHost>
            Owners = new();

        private void Claim(ILuauFlowObjectBinding binding)
        {
            if (binding == null) throw new ArgumentNullException(nameof(binding));
            ulong generation = _runtime.RuntimeId;
            lock (Owners)
            {
                if (Owners.TryGetValue(binding, out _)) throw new InvalidOperationException("Visual already bound");
                Owners.Add(binding, this);
            }
            try
            {
                if (binding is ILuauFlowBindingOwner scoped && !scoped.AcceptsRuntime(_runtime))
                    throw new InvalidOperationException("Binding belongs to another runtime");
                if (!_runtime.CanUse || generation != _runtime.RuntimeId)
                    throw new InvalidOperationException("Binding generation changed");
            }
            catch
            {
                Owners.Remove(binding);
                throw;
            }
        }

        private LfHandle Spawn(string script, uint flags, uint seed, List<ILuauFlowIntentExecutor> executors, ILuauFlowObjectBinding? shell, ulong runtimeId)
        {
            if (_runtime.RuntimeId != runtimeId || !_runtime.CanUse) throw new InvalidOperationException("Binding generation changed");
            uint name = _runtime.InternName(script);
            var record = new Record(executors);
            if (_runtime.RuntimeId != runtimeId || !_runtime.CanUse)
            {
                record.Release();
                throw new InvalidOperationException("Binding generation changed");
            }
            var h = _runtime.CreateEntity(LfHostType.Object, name, flags, 0, seed);
            if (h.Raw == 0 || _runtime.RuntimeId != runtimeId || !_runtime.CanUse)
            {
                record.Release();
                if (h.Raw == 0 && name != 0 && _runtime.RuntimeId == runtimeId && _runtime.EntityLimitReached)
                    throw new LuauFlowEntityLimitException();
                throw new InvalidOperationException("Entity creation failed");
            }
            if (h.Slot >= _slots.Length) Array.Resize(ref _slots, Math.Max(_slots.Length * 2, (int)h.Slot + 1));
            record.Handle = h;
            record.Shell = shell;
            _slots[h.Slot] = record;
            try { shell?.OnBound(h); }
            catch
            {
                if (runtimeId == _runtime.RuntimeId && ReferenceEquals(Find(h), record) && ReferenceEquals(record.Shell, shell))
                    _runtime.TryDestroy(h);
                throw;
            }
            if (runtimeId != _runtime.RuntimeId || !ReferenceEquals(Find(h), record) || !ReferenceEquals(record.Shell, shell))
                throw new InvalidOperationException("Binding changed during OnBound");
            return h;
        }

        private Record? Find(LfHandle h)
        {
            var record = h.Slot < _slots.Length ? _slots[h.Slot] : null;
            return record != null && record.Handle.Raw == h.Raw ? record : null;
        }

        public bool AttachVisual(LfHandle handle, ILuauFlowObjectBinding shell)
        {
            _runtime.RequireOwner();
            var record = Find(handle);
            if (!External || record == null || record.Removing || record.Shell != null) return false;
            ulong runtimeId = _runtime.RuntimeId;
            Claim(shell);
            if (!_runtime.CanUse || runtimeId != _runtime.RuntimeId || !ReferenceEquals(Find(handle), record) ||
                record.Removing || record.Shell != null)
            {
                Owners.Remove(shell);
                return false;
            }
            ulong attachment = ++record.Attachment;
            record.Shell = shell;
            try { shell.OnBound(handle); }
            catch
            {
                if (runtimeId == _runtime.RuntimeId && record.Attachment == attachment && ReferenceEquals(Find(handle), record) && ReferenceEquals(record.Shell, shell))
                {
                    record.Shell = null;
                    Owners.Remove(shell);
                }
                throw;
            }
            return runtimeId == _runtime.RuntimeId && record.Attachment == attachment && ReferenceEquals(Find(handle), record) && ReferenceEquals(record.Shell, shell);
        }

        public bool Unbind(LfHandle handle, ILuauFlowObjectBinding shell, byte reason = 0)
        {
            _runtime.RequireOwner();
            var record = Find(handle);
            if (record == null || record.Removing || !ReferenceEquals(record.Shell, shell)) return false;
            if (!External) return DestroyLogical(handle, reason);
            record.Shell = null;
            Owners.Remove(shell);
            shell.OnUnbound(handle);
            return true;
        }

        public bool DestroyLogical(LfHandle handle, byte reason = 0) =>
            _runtime.CanUse && Find(handle) != null && _runtime.TryDestroy(handle, reason) == LfDestroyStatus.Ok;

        public bool BeforeDestroy(LfHandle handle)
        {
            var record = Find(handle);
            if (record == null) return true;
            if (record.Removing) return false;
            record.Removing = true;
            Exception? failure = null;
            foreach (var executor in record.Executors)
            {
                try { executor.OnEntityUnbinding(handle.Raw, record.Shell); }
                catch (Exception e) { failure ??= e; }
            }
            if (failure != null) throw failure;
            return true;
        }

        public void AfterDestroy(LfHandle handle)
        {
            var record = Find(handle);
            if (record == null) return;
            _slots[handle.Slot] = null;
            record.Release();
        }

        public LfSubmitStatus Submit(in LuauFlowActionTicket ticket, ActionResult result)
        {
            if (!_runtime.CanUse) return LfSubmitStatus.Busy;
            var record = Find(new LfHandle { Raw = ticket.Handle });
            if (record == null || record.Removing) return LfSubmitStatus.InvalidTicket;
            var status = _runtime.SubmitActionDone(in ticket, result);
            if (status == LfSubmitStatus.Ok && record.Token == ticket.Token) record.Active = null;
            return status;
        }

        public bool Dispatch(in LfMessageView msg, in LuauFlowActionTicket ticket, bool hasTicket)
        {
            var r = Find(msg.Target);
            if (r == null || r.Removing) return false;
            var id = msg.MessageId;
            if (id == CancelAction.MessageId && CancelAction.TryRead(msg.Payload, out var cancel))
            {
                if (r.Token == cancel.Token && r.Active != null)
                {
                    var executor = r.Active;
                    r.Active = null;
                    executor.CancelAction(msg.Target.Raw, r.Shell, cancel.Token);
                }
                return true;
            }
            if (id == RequestDespawn.MessageId && RequestDespawn.TryRead(msg.Payload, out var request))
            {
                if (!r.Requested)
                {
                    r.Requested = true;
                    var receiver = r.Find(id) ?? (r.Executors.Length == 0 ? null : r.Executors[0]);
                    receiver?.HandleRequestDespawn(msg.Target.Raw, r.Shell, request.Reason);
                }
                return true;
            }
            bool stop = id == StopMove.MessageId || id == StopMoveFixed.MessageId;
            var route = stop && r.Moving ? r.Active : r.Find(id);
            if (route == null) return false;
            if (msg.HasAsyncToken)
            {
                r.Active = route;
                r.Token = msg.AsyncToken;
                r.Moving = id == MoveTo.MessageId || id == MoveToEntity.MessageId ||
                    id == MoveToFixed.MessageId || id == MoveToEntityFixed.MessageId;
            }
            bool accepted = route.Execute(msg.Target.Raw, r.Shell, in msg, in ticket, hasTicket);
            if (!accepted && msg.HasAsyncToken) r.Active = null;
            return accepted;
        }

        public void FlushFrame() { }
        public void OnRuntimeUnavailable(ulong runtimeId, LfUnavailableReason reason)
        {
            Exception? failure = null;
            lock (_staged) while (_staged.TryDequeue(out _)) { }
            foreach (var record in _slots)
            {
                if (record == null) continue;
                try { BeforeDestroy(record.Handle); }
                catch (Exception e) { failure ??= e; }
                try { AfterDestroy(record.Handle); }
                catch (Exception e) { failure ??= e; }
            }
            if (failure != null) throw failure;
        }
    }
}

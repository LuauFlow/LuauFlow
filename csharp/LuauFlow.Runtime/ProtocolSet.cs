// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#nullable enable
using System;
using System.Collections.Generic;
using LuauFlow.Protocol;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreDeterminism;
using LuauFlow.Protocol.CorePresentation;
using LuauFlow.Protocol.CoreRealtime;

namespace LuauFlow.Runtime
{
    internal sealed class ProtocolSet : ILfMessageMetaLookup
    {
        private readonly Dictionary<ushort,LfMessageMeta> _messages = new();
        public ulong SchemaHash { get; }
        internal ProtocolSet(LfSchemas schemas)
        {
            var hashes = new List<(string, ulong)>();
            void Add(string module, ulong hash, ReadOnlySpan<LfMessageMeta> table)
            {
                hashes.Add((module, hash));
                foreach (var msg in table) _messages.Add(msg.MessageId, msg);
            }
            Add(CoreSchema.ModuleName, CoreSchema.SchemaHash, CoreSchema.Messages);
            if ((schemas & LfSchemas.Determinism) != 0)
                Add(CoreDeterminismSchema.ModuleName, CoreDeterminismSchema.SchemaHash, CoreDeterminismSchema.Messages);
            if ((schemas & LfSchemas.Presentation) != 0)
                Add(CorePresentationSchema.ModuleName, CorePresentationSchema.SchemaHash, CorePresentationSchema.Messages);
            if ((schemas & LfSchemas.Realtime) != 0)
                Add(CoreRealtimeSchema.ModuleName, CoreRealtimeSchema.SchemaHash, CoreRealtimeSchema.Messages);
            SchemaHash = LfWire.ComputeCombinedSchemaHash(hashes.ToArray());
        }
        public bool TryGetMessageMeta(ushort id, out LfMessageMeta meta) => _messages.TryGetValue(id, out meta);

        // Every outbound handle in the four built-in schemas. Keep the borrowed wire bytes untouched.
        internal static ulong PayloadEntity(ushort id, ReadOnlySpan<byte> bytes)
        {
            switch (id)
            {
                case MoveToEntity.MessageId when MoveToEntity.TryRead(bytes, out var move): return move.GoalEntity.EntityId;
                case MoveToEntityFixed.MessageId when MoveToEntityFixed.TryRead(bytes, out var follow): return follow.GoalEntity.EntityId;
                case SetSyncedState.MessageId when SetSyncedState.TryRead(bytes, out var state): return state.LookAt.EntityId;
                case EmitSignal.MessageId when EmitSignal.TryRead(bytes, out var signal): return signal.Other.EntityId;
                default: return 0;
            }
        }
    }
}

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

        // Built-in intents have at most one payload target. Native dispatch checks all handles.
        private static readonly LfHandleVisitor ReadTarget = CaptureTarget;
        private static bool CaptureTarget(ushort offset, LfHandle handle, bool required, ref ulong entity)
        {
            if (entity == 0) entity = handle.EntityId;
            return true;
        }

        internal static ulong PayloadEntity(in LfMessageMeta meta, ReadOnlySpan<byte> bytes)
        {
            ulong id = 0;
            if (meta.VisitHandles != null && !meta.VisitHandles(bytes, ReadTarget, ref id))
                throw new InvalidOperationException("Invalid outbound payload handles");
            return id;
        }
    }
}

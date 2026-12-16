// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
using System;
using System.Runtime.InteropServices;

namespace LuauFlow.Protocol
{
    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfVec3f
    {
        public float X;
        public float Y;
        public float Z;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfHandle
    {
        public const ulong EntityIdMask = 0x0000FFFFFFFFFFFFUL;
        public ulong Raw;

        public readonly byte HostType => (byte)(Raw >> 56);
        public readonly uint Slot => (uint)(Raw & 0xFFFFFFUL);
        public readonly uint Generation => (uint)((Raw >> 24) & 0xFFFFFFUL);
        public readonly ulong EntityId => Raw & EntityIdMask;

        public readonly LfHandle WithHostType(byte hostType) =>
            new LfHandle { Raw = (Raw & 0x00FFFFFFFFFFFFFFUL) | ((ulong)hostType << 56) };
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfNameId
    {
        public uint Raw;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfFixed
    {
        public const int Scale = 10000;
        public const long MinRaw = -(1L << 53);
        public const long MaxRaw = 1L << 53;
        public long Raw;

        public readonly bool IsInValidRange() => Raw >= MinRaw && Raw <= MaxRaw;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfFixedVec3
    {
        public LfFixed X;
        public LfFixed Y;
        public LfFixed Z;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfSyncedState
    {
        public uint StateFlags;
        public byte Stance;
        public byte ActionId;
        public byte ActionCounter;
        public byte Reserved;
        public LfHandle LookAt;
    }

    public enum LfBufferDir : byte
    {
        Inbound = 0,
        Outbound = 1,
    }

    [Flags]
    public enum LfFrameFlags : ushort
    {
        None = 0,
        Outbound = 1 << 0,
        Sorted = 1 << 1,
        HasDebugMessages = 1 << 2,
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfFrameHeader
    {
        public uint Magic;
        public ushort WireVersion;
        public LfFrameFlags Flags;
        public uint SchemaHashLo;
        public uint SchemaHashHi;
        public uint FrameIndex;
        public uint MessageCount;
        public uint PayloadBytes;
        public uint Reserved;

        public readonly LfBufferDir Direction => (LfBufferDir)(Flags & LfFrameFlags.Outbound);
        public readonly ulong SchemaHash => ((ulong)SchemaHashHi << 32) | SchemaHashLo;
    }

    [StructLayout(LayoutKind.Sequential, Pack = 1)]
    public struct LfMessageHeader
    {
        public ushort MessageId;
        public ushort PayloadSize;
        public uint TargetLo;
        public uint TargetHi;

        public readonly LfHandle Target => new LfHandle { Raw = ((ulong)TargetHi << 32) | TargetLo };
    }

    public delegate bool LfPayloadValidator(ReadOnlySpan<byte> payload);

    /// <summary>Visits one raw handle at a payload-relative byte offset. Return false to stop.</summary>
    public delegate bool LfHandleVisitor(ushort offset, LfHandle handle, bool required, ref ulong state);

    /// <summary>Validates the complete payload before visiting handles in wire order.
    /// Keep the backing storage unchanged during traversal. The caller owns the state.</summary>
    public delegate bool LfHandleTraversal(ReadOnlySpan<byte> payload, LfHandleVisitor visitor, ref ulong state);

    public enum LfDispatchMode : byte { None, HostExecutor, Range }

    public readonly struct LfMessageMeta
    {
        public readonly ushort MessageId;
        public readonly LfBufferDir Direction;
        public readonly ushort PrefixSize;
        public readonly ushort MinWireSize;
        public readonly ushort MaxWireSize;
        public readonly bool HasAsyncToken;
        public readonly ushort TokenOffset;
        public readonly LfDispatchMode Dispatch;
        public readonly LfPayloadValidator? ValidatePayload;
        public readonly LfHandleTraversal? VisitHandles;

        public LfMessageMeta(ushort messageId, LfBufferDir direction, ushort prefixSize, ushort minWireSize,
            ushort maxWireSize, bool hasAsyncToken, ushort tokenOffset, LfDispatchMode dispatch,
            LfPayloadValidator? validatePayload)
            : this(messageId, direction, prefixSize, minWireSize, maxWireSize, hasAsyncToken, tokenOffset, dispatch,
                validatePayload, null) { }

        public LfMessageMeta(ushort messageId, LfBufferDir direction, ushort prefixSize, ushort minWireSize,
            ushort maxWireSize, bool hasAsyncToken, ushort tokenOffset, LfDispatchMode dispatch,
            LfPayloadValidator? validatePayload, LfHandleTraversal? visitHandles)
        {
            MessageId = messageId;
            Direction = direction;
            PrefixSize = prefixSize;
            MinWireSize = minWireSize;
            MaxWireSize = maxWireSize;
            HasAsyncToken = hasAsyncToken;
            TokenOffset = tokenOffset;
            Dispatch = dispatch;
            ValidatePayload = validatePayload;
            VisitHandles = visitHandles;
        }
    }

    /// <summary>Looks up message IDs in the modules enabled for the current schema.</summary>
    public interface ILfMessageMetaLookup
    {
        ulong SchemaHash { get; }
        bool TryGetMessageMeta(ushort messageId, out LfMessageMeta meta);
    }
}

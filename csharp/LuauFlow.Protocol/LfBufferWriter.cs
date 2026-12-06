// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
using System;

namespace LuauFlow.Protocol
{
    public ref struct LfBufferWriter
    {
        private readonly Span<byte> _buffer;
        private LfFrameHeader _header;
        private int _cursor;
        private bool _sealed;

        private LfBufferWriter(Span<byte> buffer, LfFrameFlags flags, ulong schemaHash, uint frameIndex)
        {
            _buffer = buffer;
            _header = new LfFrameHeader
            {
                Magic = LfWire.Magic,
                WireVersion = LfWire.WireVersion,
                Flags = flags,
                SchemaHashLo = unchecked((uint)schemaHash),
                SchemaHashHi = (uint)(schemaHash >> 32),
                FrameIndex = frameIndex,
            };
            _cursor = LfWire.FrameHeaderSize;
            _sealed = false;
        }

        public uint MessageCount => _header.MessageCount;

        public static bool TryCreate(Span<byte> buffer, LfFrameFlags flags, ulong schemaHash, uint frameIndex,
            out LfBufferWriter writer)
        {
            writer = default;
            if (buffer.Length < LfWire.FrameHeaderSize)
                return false;

            writer = new LfBufferWriter(buffer, flags, schemaHash, frameIndex);
            return true;
        }

        /// <summary>Gets the exact payload span for the next message without advancing the writer.</summary>
        /// <remarks>
        /// Encode into this span, then pass it to <see cref="TryWriteMessage"/> to append the message in place.
        /// Use the span before appending another message or sealing the frame. If encoding fails, the
        /// next message can reuse the same destination.
        /// </remarks>
        public readonly bool TryGetPayloadDestination(ushort payloadSize, out Span<byte> payloadDst)
        {
            payloadDst = default;
            if (_cursor == 0 || _sealed || _buffer.Length - _cursor - LfWire.MessageHeaderSize < payloadSize)
                return false;

            payloadDst = _buffer.Slice(_cursor + LfWire.MessageHeaderSize, payloadSize);
            return true;
        }

        /// <summary>Appends an encoded payload and preserves the target's raw bits.</summary>
        public bool TryWriteMessage(ushort messageId, LfHandle target, ReadOnlySpan<byte> payload)
        {
            if (payload.Length > ushort.MaxValue ||
                !TryGetPayloadDestination((ushort)payload.Length, out Span<byte> payloadDst))
                return false;

            if (payload != payloadDst)
                payload.CopyTo(payloadDst);
            var header = new LfMessageHeader
            {
                MessageId = messageId,
                PayloadSize = (ushort)payload.Length,
                TargetLo = unchecked((uint)target.Raw),
                TargetHi = (uint)(target.Raw >> 32),
            };
            LfWire.TryWriteMessageHeader(_buffer.Slice(_cursor, LfWire.MessageHeaderSize), header);
            _cursor += LfWire.MessageHeaderSize + payload.Length;
            _header.MessageCount++;
            return true;
        }

        public bool TrySeal(out int totalBytes)
        {
            totalBytes = 0;
            if (_cursor == 0 || _sealed)
                return false;

            _header.PayloadBytes = (uint)(_cursor - LfWire.FrameHeaderSize);
            LfWire.TryWriteFrameHeader(_buffer, _header);
            _sealed = true;
            totalBytes = _cursor;
            return true;
        }
    }
}

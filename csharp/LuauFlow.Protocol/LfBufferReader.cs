// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
using System;

namespace LuauFlow.Protocol
{
    public enum LfFrameError
    {
        None,
        FrameLength,
        Magic,
        WireVersion,
        Direction,
        PayloadBytes,
        MessageCount,
        MessageHeader,
        MessagePayload,
        UnknownMessage,
        MessageDirection,
        MessageSize,
        TrailingBytes,
        SchemaHashMismatch,
        InvalidPayload,
        Reserved,
    }

    public ref struct LfBufferReader
    {
        private ReadOnlySpan<byte> _remaining;

        private LfBufferReader(LfFrameHeader header, ReadOnlySpan<byte> payload)
        {
            Header = header;
            _remaining = payload;
        }

        public LfFrameHeader Header { get; }

        /// <summary>Validates the entire frame before exposing any messages.</summary>
        /// <remarks>
        /// Keep the borrowed buffer unchanged while using the reader. Outbound frames require the
        /// independently reported message count. Inbound frames may also supply an expected count.
        /// </remarks>
        public static bool TryOpen(ReadOnlySpan<byte> buffer, int totalBytes, LfBufferDir expectedDirection,
            ILfMessageMetaLookup metadata, out LfBufferReader reader, out LfFrameError error,
            uint? expectedMessageCount = null)
        {
            reader = default;
            if (metadata is null)
                throw new ArgumentNullException(nameof(metadata));

            error = Validate(buffer, totalBytes, expectedDirection, metadata, expectedMessageCount, out LfFrameHeader header);
            if (error != LfFrameError.None)
                return false;

            reader = new LfBufferReader(header, buffer.Slice(LfWire.FrameHeaderSize, totalBytes - LfWire.FrameHeaderSize));
            return true;
        }

        public bool TryReadNext(out LfMessageHeader header, out ReadOnlySpan<byte> payload)
        {
            payload = default;
            if (!LfWire.TryReadMessageHeader(_remaining, out header))
                return false;

            _remaining = _remaining.Slice(LfWire.MessageHeaderSize);
            payload = _remaining.Slice(0, header.PayloadSize);
            _remaining = _remaining.Slice(header.PayloadSize);
            return true;
        }

        private static LfFrameError Validate(ReadOnlySpan<byte> buffer, int totalBytes, LfBufferDir expectedDirection,
            ILfMessageMetaLookup metadata, uint? expectedMessageCount, out LfFrameHeader header)
        {
            header = default;
            if (totalBytes < LfWire.FrameHeaderSize || totalBytes > buffer.Length)
                return LfFrameError.FrameLength;

            LfWire.TryReadFrameHeader(buffer, out header);
            if (header.Magic != LfWire.Magic)
                return LfFrameError.Magic;
            if (header.WireVersion != LfWire.WireVersion)
                return LfFrameError.WireVersion;
            if (header.Direction != expectedDirection)
                return LfFrameError.Direction;
            if (header.Reserved != 0)
                return LfFrameError.Reserved;
            if (header.SchemaHash != metadata.SchemaHash)
                return LfFrameError.SchemaHashMismatch;

            int payloadBytes = totalBytes - LfWire.FrameHeaderSize;
            if (header.PayloadBytes != (uint)payloadBytes)
                return LfFrameError.PayloadBytes;
            if ((expectedDirection == LfBufferDir.Outbound || expectedMessageCount.HasValue) &&
                expectedMessageCount != header.MessageCount)
                return LfFrameError.MessageCount;

            ReadOnlySpan<byte> remaining = buffer.Slice(LfWire.FrameHeaderSize, payloadBytes);
            for (uint messageIndex = 0; messageIndex < header.MessageCount; messageIndex++)
            {
                if (!LfWire.TryReadMessageHeader(remaining, out LfMessageHeader message))
                    return LfFrameError.MessageHeader;

                remaining = remaining.Slice(LfWire.MessageHeaderSize);
                if (remaining.Length < message.PayloadSize)
                    return LfFrameError.MessagePayload;
                if (!metadata.TryGetMessageMeta(message.MessageId, out LfMessageMeta meta))
                    return LfFrameError.UnknownMessage;
                if (meta.Direction != expectedDirection)
                    return LfFrameError.MessageDirection;
                if (message.PayloadSize < meta.MinWireSize || message.PayloadSize > meta.MaxWireSize)
                    return LfFrameError.MessageSize;
                if (meta.ValidatePayload != null && !meta.ValidatePayload(remaining.Slice(0, message.PayloadSize)))
                    return LfFrameError.InvalidPayload;

                remaining = remaining.Slice(message.PayloadSize);
            }

            return remaining.IsEmpty ? LfFrameError.None : LfFrameError.TrailingBytes;
        }
    }
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
using System;
using System.Buffers.Binary;

namespace LuauFlow.Protocol
{
    public static class LfWire
    {
        public const uint Magic = 0x4642464Cu;
        public const ushort WireVersion = 1;
        public const int FrameHeaderSize = 32;
        public const int MessageHeaderSize = 12;

        private const ulong FnvOffset = 0xCBF29CE484222325UL;
        private const ulong FnvPrime = 0x100000001B3UL;

        public static byte ReadBool(ReadOnlySpan<byte> src) => (byte)(src[0] == 0 ? 0 : 1);
        public static sbyte ReadI8(ReadOnlySpan<byte> src) => unchecked((sbyte)src[0]);
        public static byte ReadU8(ReadOnlySpan<byte> src) => src[0];
        public static short ReadI16(ReadOnlySpan<byte> src) => BinaryPrimitives.ReadInt16LittleEndian(src);
        public static ushort ReadU16(ReadOnlySpan<byte> src) => BinaryPrimitives.ReadUInt16LittleEndian(src);
        public static int ReadI32(ReadOnlySpan<byte> src) => BinaryPrimitives.ReadInt32LittleEndian(src);
        public static uint ReadU32(ReadOnlySpan<byte> src) => BinaryPrimitives.ReadUInt32LittleEndian(src);

        public static void WriteBool(Span<byte> dst, byte value) => dst[0] = (byte)(value == 0 ? 0 : 1);
        public static void WriteI8(Span<byte> dst, sbyte value) => dst[0] = unchecked((byte)value);
        public static void WriteU8(Span<byte> dst, byte value) => dst[0] = value;
        public static void WriteI16(Span<byte> dst, short value) => BinaryPrimitives.WriteInt16LittleEndian(dst, value);
        public static void WriteU16(Span<byte> dst, ushort value) => BinaryPrimitives.WriteUInt16LittleEndian(dst, value);
        public static void WriteI32(Span<byte> dst, int value) => BinaryPrimitives.WriteInt32LittleEndian(dst, value);
        public static void WriteU32(Span<byte> dst, uint value) => BinaryPrimitives.WriteUInt32LittleEndian(dst, value);

        public static float ReadF32(ReadOnlySpan<byte> src) => BitConverter.Int32BitsToSingle(ReadI32(src));
        public static void WriteF32(Span<byte> dst, float value) => WriteI32(dst, BitConverter.SingleToInt32Bits(value));

        public static double ReadF64(ReadOnlySpan<byte> src) =>
            BitConverter.Int64BitsToDouble(BinaryPrimitives.ReadInt64LittleEndian(src));

        public static void WriteF64(Span<byte> dst, double value) =>
            BinaryPrimitives.WriteInt64LittleEndian(dst, BitConverter.DoubleToInt64Bits(value));

        public static LfHandle ReadHandle(ReadOnlySpan<byte> src) =>
            new LfHandle { Raw = BinaryPrimitives.ReadUInt64LittleEndian(src) };

        public static void WriteHandle(Span<byte> dst, LfHandle value) =>
            BinaryPrimitives.WriteUInt64LittleEndian(dst, value.Raw);

        public static LfNameId ReadName(ReadOnlySpan<byte> src) => new LfNameId { Raw = ReadU32(src) };
        public static void WriteName(Span<byte> dst, LfNameId value) => WriteU32(dst, value.Raw);

        public static LfVec3f ReadVec3(ReadOnlySpan<byte> src) =>
            new LfVec3f { X = ReadF32(src), Y = ReadF32(src.Slice(4)), Z = ReadF32(src.Slice(8)) };

        public static void WriteVec3(Span<byte> dst, LfVec3f value)
        {
            dst = dst.Slice(0, 12);
            WriteF32(dst, value.X);
            WriteF32(dst.Slice(4), value.Y);
            WriteF32(dst.Slice(8), value.Z);
        }

        public static bool ReadFixed(ReadOnlySpan<byte> src, out LfFixed value)
        {
            value = default;
            if (!BinaryPrimitives.TryReadInt64LittleEndian(src, out long raw))
                return false;

            var decoded = new LfFixed { Raw = raw };
            if (!decoded.IsInValidRange())
                return false;

            value = decoded;
            return true;
        }

        public static bool WriteFixed(Span<byte> dst, LfFixed value) =>
            value.IsInValidRange() && BinaryPrimitives.TryWriteInt64LittleEndian(dst, value.Raw);

        public static bool ReadFixedVec3(ReadOnlySpan<byte> src, out LfFixedVec3 value)
        {
            value = default;
            if (src.Length < 24 || !ReadFixed(src, out LfFixed x) ||
                !ReadFixed(src.Slice(8), out LfFixed y) || !ReadFixed(src.Slice(16), out LfFixed z))
                return false;

            value = new LfFixedVec3 { X = x, Y = y, Z = z };
            return true;
        }

        public static bool WriteFixedVec3(Span<byte> dst, LfFixedVec3 value)
        {
            if (dst.Length < 24 || !value.X.IsInValidRange() || !value.Y.IsInValidRange() || !value.Z.IsInValidRange())
                return false;

            BinaryPrimitives.WriteInt64LittleEndian(dst, value.X.Raw);
            BinaryPrimitives.WriteInt64LittleEndian(dst.Slice(8), value.Y.Raw);
            BinaryPrimitives.WriteInt64LittleEndian(dst.Slice(16), value.Z.Raw);
            return true;
        }

        public static bool IsZero(ReadOnlySpan<byte> bytes)
        {
            foreach (byte value in bytes)
                if (value != 0)
                    return false;
            return true;
        }

        public static bool TryReadFrameHeader(ReadOnlySpan<byte> src, out LfFrameHeader header)
        {
            header = default;
            if (src.Length < FrameHeaderSize)
                return false;

            header.Magic = ReadU32(src);
            header.WireVersion = ReadU16(src.Slice(4));
            header.Flags = (LfFrameFlags)ReadU16(src.Slice(6));
            header.SchemaHashLo = ReadU32(src.Slice(8));
            header.SchemaHashHi = ReadU32(src.Slice(12));
            header.FrameIndex = ReadU32(src.Slice(16));
            header.MessageCount = ReadU32(src.Slice(20));
            header.PayloadBytes = ReadU32(src.Slice(24));
            header.Reserved = ReadU32(src.Slice(28));
            return true;
        }

        public static bool TryWriteFrameHeader(Span<byte> dst, LfFrameHeader header)
        {
            if (dst.Length < FrameHeaderSize)
                return false;

            WriteU32(dst, header.Magic);
            WriteU16(dst.Slice(4), header.WireVersion);
            WriteU16(dst.Slice(6), (ushort)header.Flags);
            WriteU32(dst.Slice(8), header.SchemaHashLo);
            WriteU32(dst.Slice(12), header.SchemaHashHi);
            WriteU32(dst.Slice(16), header.FrameIndex);
            WriteU32(dst.Slice(20), header.MessageCount);
            WriteU32(dst.Slice(24), header.PayloadBytes);
            WriteU32(dst.Slice(28), header.Reserved);
            return true;
        }

        public static bool TryReadMessageHeader(ReadOnlySpan<byte> src, out LfMessageHeader header)
        {
            header = default;
            if (src.Length < MessageHeaderSize)
                return false;

            header.MessageId = ReadU16(src);
            header.PayloadSize = ReadU16(src.Slice(2));
            header.TargetLo = ReadU32(src.Slice(4));
            header.TargetHi = ReadU32(src.Slice(8));
            return true;
        }

        public static bool TryWriteMessageHeader(Span<byte> dst, LfMessageHeader header)
        {
            if (dst.Length < MessageHeaderSize)
                return false;

            WriteU16(dst, header.MessageId);
            WriteU16(dst.Slice(2), header.PayloadSize);
            WriteU32(dst.Slice(4), header.TargetLo);
            WriteU32(dst.Slice(8), header.TargetHi);
            return true;
        }

        public static ulong ComputeFnv1a64(ReadOnlySpan<byte> bytes)
        {
            ulong hash = FnvOffset;
            foreach (byte value in bytes)
                hash = HashByte(hash, value);
            return hash;
        }

        /// <summary>Hashes the enabled set of uniquely named ASCII IDL modules in ordinal name order.</summary>
        public static ulong ComputeCombinedSchemaHash(ReadOnlySpan<(string ModuleName, ulong SchemaHash)> modules)
        {
            ulong hash = FnvOffset;
            string previousName = string.Empty;

            // Select the next name without a sorting buffer or changing the caller's module order.
            for (int visited = 0; visited < modules.Length; visited++)
            {
                int next = -1;
                for (int candidate = 0; candidate < modules.Length; candidate++)
                {
                    string name = modules[candidate].ModuleName;
                    if (string.CompareOrdinal(name, previousName) > 0 &&
                        (next < 0 || string.CompareOrdinal(name, modules[next].ModuleName) < 0))
                        next = candidate;
                }

                if (next < 0)
                    throw new ArgumentException("Module names must be nonempty and unique.", nameof(modules));

                var (moduleName, schemaHash) = modules[next];
                foreach (char value in moduleName)
                {
                    if (value > 0x7F)
                        throw new ArgumentException("IDL module names must be ASCII.", nameof(modules));
                    hash = HashByte(hash, (byte)value);
                }

                hash = HashByte(hash, (byte)'=');
                for (int shift = 60; shift >= 0; shift -= 4)
                    hash = HashByte(hash, (byte)"0123456789ABCDEF"[(int)((schemaHash >> shift) & 0xF)]);
                hash = HashByte(hash, (byte)'\n');
                previousName = moduleName;
            }

            return hash;
        }

        private static ulong HashByte(ulong hash, byte value) => unchecked((hash ^ value) * FnvPrime);
    }
}

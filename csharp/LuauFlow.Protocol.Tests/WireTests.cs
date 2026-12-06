// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
using System;
using System.Runtime.InteropServices;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreDeterminism;
using LuauFlow.Protocol.CorePresentation;
using LuauFlow.Protocol.CoreRealtime;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace LuauFlow.Protocol.Tests;

[TestClass]
public sealed class WireTests
{
    [TestMethod]
    public void BaseTypesHavePackedLayouts()
    {
        Assert.AreEqual(12, Marshal.SizeOf<LfVec3f>());
        Assert.AreEqual(8, Marshal.SizeOf<LfHandle>());
        Assert.AreEqual(4, Marshal.SizeOf<LfNameId>());
        Assert.AreEqual(8, Marshal.SizeOf<LfFixed>());
        Assert.AreEqual(24, Marshal.SizeOf<LfFixedVec3>());
        Assert.AreEqual(16, Marshal.SizeOf<LfSyncedState>());
        Assert.AreEqual(8, Marshal.OffsetOf<LfSyncedState>(nameof(LfSyncedState.LookAt)).ToInt32());
        Assert.AreEqual(32, Marshal.SizeOf<LfFrameHeader>());
        Assert.AreEqual(12, Marshal.SizeOf<LfMessageHeader>());
        Assert.AreEqual(3, Marshal.SizeOf<LfMessageMeta>());
        Assert.AreEqual(10000, LfFixed.Scale);
    }

    [TestMethod]
    public void PrimitiveCodecsUseLittleEndianAndPreserveFloatingPointBits()
    {
        Span<byte> bytes = stackalloc byte[16];
        Span<byte> wire = bytes.Slice(3);

        LfWire.WriteI8(wire, -2);
        Assert.AreEqual((byte)0xFE, wire[0]);
        Assert.AreEqual((sbyte)-2, LfWire.ReadI8(wire));
        LfWire.WriteU8(wire, 0xE2);
        Assert.AreEqual((byte)0xE2, wire[0]);
        Assert.AreEqual((byte)0xE2, LfWire.ReadU8(wire));
        LfWire.WriteI16(wire, -32510);
        Assert.IsTrue(wire.Slice(0, 2).SequenceEqual(Convert.FromHexString("0281")));
        Assert.AreEqual((short)-32510, LfWire.ReadI16(wire));
        LfWire.WriteU16(wire, 0xCDEF);
        Assert.IsTrue(wire.Slice(0, 2).SequenceEqual(Convert.FromHexString("EFCD")));
        Assert.AreEqual((ushort)0xCDEF, LfWire.ReadU16(wire));
        LfWire.WriteI32(wire, unchecked((int)0x89ABCDEF));
        Assert.IsTrue(wire.Slice(0, 4).SequenceEqual(Convert.FromHexString("EFCDAB89")));
        Assert.AreEqual(unchecked((int)0x89ABCDEF), LfWire.ReadI32(wire));
        LfWire.WriteU32(wire, 0xFEDCBA98);
        Assert.IsTrue(wire.Slice(0, 4).SequenceEqual(Convert.FromHexString("98BADCFE")));
        Assert.AreEqual(0xFEDCBA98u, LfWire.ReadU32(wire));

        const int f32Bits = unchecked((int)0x80000000);
        LfWire.WriteF32(wire, BitConverter.Int32BitsToSingle(f32Bits));
        Assert.IsTrue(wire.Slice(0, 4).SequenceEqual(Convert.FromHexString("00000080")));
        Assert.AreEqual(f32Bits, BitConverter.SingleToInt32Bits(LfWire.ReadF32(wire)));
        const long f64Bits = 0x7FF8123456789ABC;
        LfWire.WriteF64(wire, BitConverter.Int64BitsToDouble(f64Bits));
        Assert.IsTrue(wire.Slice(0, 8).SequenceEqual(Convert.FromHexString("BC9A78563412F87F")));
        Assert.AreEqual(f64Bits, BitConverter.DoubleToInt64Bits(LfWire.ReadF64(wire)));

        LfWire.WriteName(wire, new LfNameId { Raw = 0xABCDEF01 });
        Assert.IsTrue(wire.Slice(0, 4).SequenceEqual(Convert.FromHexString("01EFCDAB")));
        Assert.AreEqual(0xABCDEF01u, LfWire.ReadName(wire).Raw);
        var position = new LfVec3f { X = 1.25f, Y = -2.5f, Z = 3.75f };
        LfWire.WriteVec3(wire, position);
        Assert.IsTrue(wire.Slice(0, 12).SequenceEqual(Convert.FromHexString("0000A03F000020C000007040")));
        Assert.AreEqual(position, LfWire.ReadVec3(wire));
    }

    [TestMethod]
    public void BooleanCodecsNormalizeNonzeroBytes()
    {
        Span<byte> bytes = stackalloc byte[Perceived.WireSize];
        bytes.Clear();
        bytes[^1] = 0xFE;
        Assert.AreEqual((byte)1, LfWire.ReadBool(bytes.Slice(bytes.Length - 1)));
        Assert.IsTrue(Perceived.TryRead(bytes, out Perceived decoded));
        Assert.AreEqual((byte)1, decoded.Gained);
        decoded.Gained = 0xFE;
        Assert.IsTrue(decoded.TryWrite(bytes));
        Assert.AreEqual((byte)1, bytes[^1]);
        LfWire.WriteBool(bytes, 0xFE);
        Assert.AreEqual((byte)1, bytes[0]);
        LfWire.WriteBool(bytes, 0);
        Assert.AreEqual((byte)0, LfWire.ReadBool(bytes));
    }

    [TestMethod]
    [DataRow(0UL, "0000000000000000")]
    [DataRow(1UL, "0100000000000000")]
    [DataRow(0xFFFFFFFFFFFFUL, "FFFFFFFFFFFF0000")]
    [DataRow(0xA75B123456654321UL, "2143655634125BA7")]
    public void HandlePreservesWireBitsAndExtractsEntityId(ulong raw, string hex)
    {
        Span<byte> bytes = stackalloc byte[11];
        Span<byte> wire = bytes.Slice(3);
        LfWire.WriteHandle(wire, new LfHandle { Raw = raw });
        Assert.IsTrue(wire.SequenceEqual(Convert.FromHexString(hex)));
        LfHandle handle = LfWire.ReadHandle(wire);
        Assert.AreEqual(raw, handle.Raw);
        Assert.AreEqual((byte)(raw >> 56), handle.HostType);
        Assert.AreEqual((uint)(raw & 0xFFFFFFUL), handle.Slot);
        Assert.AreEqual((uint)((raw >> 24) & 0xFFFFFFUL), handle.Generation);
        Assert.AreEqual(raw & 0xFFFFFFFFFFFFUL, handle.EntityId);
        Assert.AreEqual((raw & 0x00FFFFFFFFFFFFFFUL) | 0xC300000000000000UL, handle.WithHostType(0xC3).Raw);
    }

    [TestMethod]
    [DataRow(0L, "0000000000000000", true)]
    [DataRow(1L, "0100000000000000", true)]
    [DataRow(-9007199254740993L, "FFFFFFFFFFFFDFFF", false)]
    [DataRow(-9007199254740992L, "000000000000E0FF", true)]
    [DataRow(-9007199254740991L, "010000000000E0FF", true)]
    [DataRow(9007199254740992L, "0000000000002000", true)]
    [DataRow(9007199254740993L, "0100000000002000", false)]
    public void FixedBoundsMatchGoldenInt64Bytes(long raw, string hex, bool valid)
    {
        Span<byte> buffer = stackalloc byte[3 + DebugLog.WireSize];
        Span<byte> message = buffer.Slice(3);
        Span<byte> wire = message.Slice(5);
        byte[] golden = Convert.FromHexString(hex);
        var value = new LfFixed { Raw = raw };
        var log = new DebugLog { Level = 1, Text = new LfNameId { Raw = 0x11223344 }, Value = value };

        message.Fill(0xCC);
        byte[] original = message.ToArray();
        Assert.AreEqual(valid, value.IsInValidRange());
        Assert.AreEqual(valid, LfWire.WriteFixed(wire, value));
        Assert.AreEqual(valid, log.TryWrite(message));
        Assert.IsTrue(valid ? wire.SequenceEqual(golden) : message.SequenceEqual(original));

        golden.CopyTo(wire);
        Assert.AreEqual(valid, LfWire.ReadFixed(wire, out LfFixed decoded));
        Assert.AreEqual(valid, DebugLog.TryRead(message, out DebugLog decodedLog));
        Assert.AreEqual(valid ? raw : 0, decoded.Raw);
        Assert.AreEqual(valid ? raw : 0, decodedLog.Value.Raw);
        Assert.IsFalse(LfWire.ReadFixed(wire.Slice(1), out _));
        Assert.IsFalse(LfWire.WriteFixed(wire.Slice(1), value));
    }

    [TestMethod]
    public void FixedVectorRejectsAnInvalidLaneWithoutWritingOrPublishingPartialData()
    {
        Span<byte> buffer = stackalloc byte[27];
        Span<byte> wire = buffer.Slice(3);
        byte[] golden = Convert.FromHexString("0100000000000000000000000000E0FF0000000000002000");
        var vector = new LfFixedVec3
        {
            X = new LfFixed { Raw = 1 }, Y = new LfFixed { Raw = LfFixed.MinRaw }, Z = new LfFixed { Raw = LfFixed.MaxRaw },
        };
        Assert.IsTrue(LfWire.WriteFixedVec3(wire, vector));
        Assert.IsTrue(wire.SequenceEqual(golden));
        Assert.IsTrue(LfWire.ReadFixedVec3(wire, out LfFixedVec3 decoded));
        Assert.AreEqual(vector, decoded);
        Assert.IsFalse(LfWire.ReadFixedVec3(wire.Slice(1), out _));
        Assert.IsFalse(LfWire.WriteFixedVec3(wire.Slice(1), vector));

        vector.Z.Raw++;
        Assert.IsFalse(LfWire.WriteFixedVec3(wire, vector));
        Assert.IsTrue(wire.SequenceEqual(golden));
        wire[16] = 1;
        Assert.IsFalse(LfWire.ReadFixedVec3(wire, out decoded));
        Assert.AreEqual(default(LfFixedVec3), decoded);

        Span<byte> message = stackalloc byte[InputCommandFixed.WireSize];
        message.Fill(0xCC);
        var command = new InputCommandFixed { Axis = vector };
        byte[] original = message.ToArray();
        Assert.IsFalse(command.TryWrite(message));
        Assert.IsTrue(message.SequenceEqual(original));
        wire.CopyTo(message.Slice(4));
        Assert.IsFalse(InputCommandFixed.TryRead(message, out InputCommandFixed decodedCommand));
        Assert.AreEqual(default(InputCommandFixed), decodedCommand);
    }

    [TestMethod]
    public void HeaderCodecsRejectShortSpans()
    {
        Span<byte> bytes = stackalloc byte[31];
        bytes.Fill(0xCC);
        byte[] original = bytes.ToArray();
        Assert.IsFalse(LfWire.TryReadFrameHeader(bytes, out _));
        Assert.IsFalse(LfWire.TryWriteFrameHeader(bytes, default));
        Assert.IsFalse(LfWire.TryReadMessageHeader(bytes.Slice(20), out _));
        Assert.IsFalse(LfWire.TryWriteMessageHeader(bytes.Slice(20), default));
        Assert.IsTrue(bytes.SequenceEqual(original));
    }

    [TestMethod]
    public void SchemaHashesMatchGeneratorGoldens()
    {
        Assert.AreEqual(0xCBF29CE484222325UL, LfWire.ComputeFnv1a64(ReadOnlySpan<byte>.Empty));
        Assert.AreEqual(0xA430D84680AABD0BUL, LfWire.ComputeFnv1a64("hello"u8));
        Assert.AreEqual(0x71BEBA074803982AUL, CoreSchema.SchemaHash);
        Assert.AreEqual(0x357F8E660830F733UL, CoreDeterminismSchema.SchemaHash);
        Assert.AreEqual(0xBB033A6D50A06C29UL, CorePresentationSchema.SchemaHash);
        Assert.AreEqual(0xC01111326194E578UL, CoreRealtimeSchema.SchemaHash);
        var modules = AllModules();
        Assert.AreEqual(FrameTests.SchemaHash, LfWire.ComputeCombinedSchemaHash(modules));
        Array.Reverse(modules);
        Assert.AreEqual(FrameTests.SchemaHash, LfWire.ComputeCombinedSchemaHash(modules));
        Assert.AreEqual(0x00F838445F2A7CDDUL, LfWire.ComputeCombinedSchemaHash(modules.AsSpan(2, 1)));
        Assert.AreEqual(0xCBF29CE484222325UL, LfWire.ComputeCombinedSchemaHash(default));
    }

    [TestMethod]
    public void SteadyStateReadWriteAllocatesZeroManagedBytes()
    {
        var modules = AllModules();
        var lookup = FixtureMessageLookup.All;
        Span<byte> frame = stackalloc byte[128];
        bool success = true;
        for (int i = 0; i < 20_000; i++)
            success &= RoundTrip(frame.Slice(3), lookup, modules);
        Assert.IsTrue(success);

        long before = GC.GetAllocatedBytesForCurrentThread();
        for (int i = 0; i < 20_000; i++)
            success &= RoundTrip(frame.Slice(3), lookup, modules);
        long allocated = GC.GetAllocatedBytesForCurrentThread() - before;

        Assert.IsTrue(success);
        Assert.AreEqual(0L, allocated);
    }

    private static bool RoundTrip(Span<byte> frame, ILfMessageMetaLookup lookup, ReadOnlySpan<(string, ulong)> modules)
    {
        Span<byte> fixedBytes = stackalloc byte[sizeof(long)];
        var message = new MoveToEntityFixed
        {
            Token = 123, GoalEntity = new LfHandle { Raw = 1 }, AcceptRadius = new LfFixed { Raw = 17 }, SpeedMode = 3,
        };
        ulong hash = LfWire.ComputeCombinedSchemaHash(modules);
        return hash == FrameTests.SchemaHash &&
            LfBufferWriter.TryCreate(frame, LfFrameFlags.Outbound, hash, 42, out LfBufferWriter writer) &&
            writer.TryGetPayloadDestination(MoveToEntityFixed.WireSize, out Span<byte> payload) &&
            message.TryWrite(payload) &&
            writer.TryWriteMessage(MoveToEntityFixed.MessageId, message.GoalEntity, payload) &&
            writer.TrySeal(out int length) &&
            LfBufferReader.TryOpen(frame, length, LfBufferDir.Outbound, lookup,
                out LfBufferReader reader, out _, expectedMessageCount: 1) &&
            reader.TryReadNext(out LfMessageHeader header, out ReadOnlySpan<byte> read) &&
            MoveToEntityFixed.TryRead(read, out MoveToEntityFixed decoded) &&
            header.Target.Raw == 1 && decoded.Token == 123 && decoded.GoalEntity.Raw == 1 &&
            decoded.AcceptRadius.Raw == 17 && decoded.SpeedMode == 3 &&
            LfWire.WriteFixed(fixedBytes, decoded.AcceptRadius) &&
            LfWire.ReadFixed(fixedBytes, out LfFixed fixedValue) && fixedValue.Raw == 17 &&
            !reader.TryReadNext(out _, out _);
    }

    private static (string, ulong)[] AllModules() => new[]
    {
        (CoreRealtimeSchema.ModuleName, CoreRealtimeSchema.SchemaHash),
        (CoreSchema.ModuleName, CoreSchema.SchemaHash),
        (CorePresentationSchema.ModuleName, CorePresentationSchema.SchemaHash),
        (CoreDeterminismSchema.ModuleName, CoreDeterminismSchema.SchemaHash),
    };
}

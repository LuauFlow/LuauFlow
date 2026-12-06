// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreDeterminism;
using LuauFlow.Protocol.CorePresentation;
using LuauFlow.Protocol.CoreRealtime;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace LuauFlow.Protocol.Tests;

[TestClass]
public sealed class FrameTests
{
    internal const ulong SchemaHash = 0x94D51253A553B371UL;
    private const uint FrameIndex = 0xFFFFFFFE;
    private const ulong HostHandle = 0xA75B123456654321UL;
    private const ulong EntityId = HostHandle & LfHandle.EntityIdMask;

    // Docs/03 §2 wire bytes, encoded independently of the generated C# readers and writers.
    private const string InboundHex =
        "4C4642460100020071B353A55312D594FEFFFFFF030000004B00000000000000" +
        "01000E002143655634125BA778563412547698ABC4D3E2F1EEDD" +
        "010F14002143655634125BA72143655634125BA7010000000000E0FF78563412" +
        "0301050000000000000000003A000020C0";

    private const string OutboundHex =
        "4C4642460100050071B353A55312D594FEFFFFFF040000006200000000000000" +
        "820F15002143655634120000785634122143655634120000000000000000200024" +
        "80021000214365563412000009000000020304052143655634120000" +
        "830F00002143655634120000" +
        "F1000D00000000000000000011785634120100000000000000";

    [TestMethod]
    public void InboundFrameMatchesGoldenBytes()
    {
        LfBufferReader reader = OpenAndReencodeGoldenFrame(InboundHex, LfBufferDir.Inbound, LfFrameFlags.Sorted, 3);
        Assert.IsTrue(reader.TryReadNext(out LfMessageHeader header, out ReadOnlySpan<byte> payload));
        Assert.AreEqual(EntitySpawned.MessageId, header.MessageId);
        Assert.AreEqual(HostHandle, header.Target.Raw);
        Assert.IsTrue(EntitySpawned.TryRead(payload, out EntitySpawned spawned));
        Assert.AreEqual(0xDDEE, (int)spawned.HostEpoch);

        Assert.IsTrue(reader.TryReadNext(out header, out payload));
        Assert.AreEqual(DamagedFixed.MessageId, header.MessageId);
        Assert.AreEqual(HostHandle, header.Target.Raw);
        Assert.IsTrue(DamagedFixed.TryRead(payload, out DamagedFixed damaged));
        Assert.AreEqual(HostHandle, damaged.Instigator.Raw);
        Assert.AreEqual(LfFixed.MinRaw + 1, damaged.Amount.Raw);

        Assert.IsTrue(reader.TryReadNext(out header, out payload));
        Assert.AreEqual(MovementEvent.MessageId, header.MessageId);
        Assert.AreEqual(0UL, header.Target.Raw);
        Assert.IsTrue(MovementEvent.TryRead(payload, out MovementEvent movement));
        Assert.AreEqual(-2.5f, movement.Speed);
        Assert.IsFalse(reader.TryReadNext(out _, out _));
    }

    [TestMethod]
    public void OutboundFrameMatchesGoldenBytes()
    {
        const LfFrameFlags flags = LfFrameFlags.Outbound | LfFrameFlags.HasDebugMessages;
        LfBufferReader reader = OpenAndReencodeGoldenFrame(OutboundHex, LfBufferDir.Outbound, flags, 4);
        Assert.IsTrue(reader.TryReadNext(out LfMessageHeader header, out ReadOnlySpan<byte> payload));
        Assert.AreEqual(MoveToEntityFixed.MessageId, header.MessageId);
        Assert.AreEqual(EntityId, header.Target.Raw);
        Assert.IsTrue(MoveToEntityFixed.TryRead(payload, out MoveToEntityFixed move));
        Assert.AreEqual(EntityId, move.GoalEntity.Raw);
        Assert.AreEqual(LfFixed.MaxRaw, move.AcceptRadius.Raw);

        Assert.IsTrue(reader.TryReadNext(out header, out payload));
        Assert.AreEqual(SetSyncedState.MessageId, header.MessageId);
        Assert.IsTrue(SetSyncedState.TryRead(payload, out SetSyncedState state));
        Assert.AreEqual(EntityId, state.LookAt.Raw);

        Assert.IsTrue(reader.TryReadNext(out header, out payload));
        Assert.AreEqual(StopMoveFixed.MessageId, header.MessageId);
        Assert.IsTrue(payload.IsEmpty);
        Assert.IsTrue(StopMoveFixed.TryRead(payload, out _));

        Assert.IsTrue(reader.TryReadNext(out header, out payload));
        Assert.AreEqual(DebugLog.MessageId, header.MessageId);
        Assert.IsTrue(DebugLog.TryRead(payload, out DebugLog log));
        Assert.AreEqual(1L, log.Value.Raw);
        Assert.IsFalse(reader.TryReadNext(out _, out _));
    }

    [TestMethod]
    [DataRow(LfFixed.MinRaw - 1, false)]
    [DataRow(LfFixed.MinRaw, true)]
    [DataRow(LfFixed.MaxRaw, true)]
    [DataRow(LfFixed.MaxRaw + 1, false)]
    public void FixedPodAmountValidatesBeforeFrameIsExposed(long raw, bool valid)
    {
        var frame = Convert.FromHexString(InboundHex);
        int amount = LfWire.FrameHeaderSize + 2 * LfWire.MessageHeaderSize + EntitySpawned.WireSize + 8;
        BinaryPrimitives.WriteInt64LittleEndian(frame.AsSpan(amount, 8), raw);
        Assert.AreEqual(valid, LfBufferReader.TryOpen(frame, frame.Length, LfBufferDir.Inbound,
            FixtureMessageLookup.All, out var reader, out var error));
        Assert.AreEqual(valid, reader.TryReadNext(out _, out _));
        if (!valid)
            Assert.AreEqual(LfFrameError.InvalidPayload, error);
    }

    [TestMethod]
    [DataRow(0, "00464246", 0, LfFrameError.Magic)]
    [DataRow(4, "0200", 0, LfFrameError.WireVersion)]
    [DataRow(6, "0300", 0, LfFrameError.Direction)]
    [DataRow(8, "0000", 0, LfFrameError.SchemaHashMismatch)]
    [DataRow(28, "0100", 0, LfFrameError.Reserved)]
    [DataRow(24, "FFFFFFFF", 0, LfFrameError.PayloadBytes)]
    [DataRow(0, "", -1, LfFrameError.PayloadBytes)]
    [DataRow(24, "4A000000", -1, LfFrameError.MessagePayload)]
    [DataRow(24, "3F000000", -12, LfFrameError.MessageHeader)]
    [DataRow(24, "4C000000", 1, LfFrameError.TrailingBytes)]
    [DataRow(20, "02000000", 0, LfFrameError.TrailingBytes)]
    [DataRow(20, "FFFFFFFF", 0, LfFrameError.MessageHeader)]
    [DataRow(90, "FFFF", 0, LfFrameError.UnknownMessage)]
    [DataRow(90, "8500", 0, LfFrameError.MessageDirection)]
    [DataRow(92, "0400", 0, LfFrameError.MessageSize)]
    public void InvalidFrameNeverExposesMessages(int offset, string replacement, int lengthAdjustment, LfFrameError expected)
    {
        byte[] golden = Convert.FromHexString(InboundHex);
        Span<byte> frame = new byte[golden.Length + 4].AsSpan(3);
        golden.CopyTo(frame);
        Convert.FromHexString(replacement).CopyTo(frame.Slice(offset));

        Assert.IsFalse(LfBufferReader.TryOpen(frame, golden.Length + lengthAdjustment, LfBufferDir.Inbound,
            FixtureMessageLookup.All, out LfBufferReader reader, out LfFrameError error));
        Assert.AreEqual(expected, error);
        Assert.IsFalse(reader.TryReadNext(out _, out _));
    }

    [TestMethod]
    [DataRow(-1)]
    [DataRow(0)]
    [DataRow(31)]
    [DataRow(108)]
    [DataRow(int.MaxValue)]
    public void RejectsLengthsOutsideBuffer(int totalBytes)
    {
        byte[] golden = Convert.FromHexString(InboundHex);
        Assert.IsFalse(LfBufferReader.TryOpen(golden, totalBytes, LfBufferDir.Inbound, FixtureMessageLookup.All,
            out _, out LfFrameError error));
        Assert.AreEqual(LfFrameError.FrameLength, error);
    }

    [TestMethod]
    public void RejectsMismatchedOrMissingOutboundYieldCount()
    {
        byte[] golden = Convert.FromHexString(OutboundHex);
        Assert.IsFalse(LfBufferReader.TryOpen(golden, golden.Length, LfBufferDir.Outbound, FixtureMessageLookup.All,
            out _, out LfFrameError error, expectedMessageCount: 3));
        Assert.AreEqual(LfFrameError.MessageCount, error);
        Assert.IsFalse(LfBufferReader.TryOpen(golden, golden.Length, LfBufferDir.Outbound, FixtureMessageLookup.All,
            out _, out error));
        Assert.AreEqual(LfFrameError.MessageCount, error);
    }

    [TestMethod]
    public void RejectsMessagesFromDisabledModules()
    {
        byte[] golden = Convert.FromHexString(InboundHex);
        Assert.IsFalse(LfBufferReader.TryOpen(golden, golden.Length, LfBufferDir.Inbound, FixtureMessageLookup.CoreOnly,
            out LfBufferReader reader, out LfFrameError error));
        Assert.AreEqual(LfFrameError.SchemaHashMismatch, error);
        LfWire.WriteU32(golden.AsSpan(8), (uint)FixtureMessageLookup.CoreOnly.SchemaHash);
        LfWire.WriteU32(golden.AsSpan(12), (uint)(FixtureMessageLookup.CoreOnly.SchemaHash >> 32));
        Assert.IsFalse(LfBufferReader.TryOpen(golden, golden.Length, LfBufferDir.Inbound, FixtureMessageLookup.CoreOnly,
            out reader, out error));
        Assert.AreEqual(LfFrameError.UnknownMessage, error);
        Assert.IsFalse(reader.TryReadNext(out _, out _));
    }

    [TestMethod]
    public void WriterCapacityFailurePreservesCursorAndPriorMessages()
    {
        Span<byte> frame = stackalloc byte[3 + LfWire.FrameHeaderSize + LfWire.MessageHeaderSize + EntityDespawned.WireSize];
        frame.Fill(0xCC);
        Span<byte> payload = stackalloc byte[] { 7 };
        Assert.IsFalse(LfBufferWriter.TryCreate(frame.Slice(0, 31), 0, 0, 0, out LfBufferWriter invalid));
        Assert.IsFalse(invalid.TrySeal(out _));
        Assert.IsFalse(invalid.TryGetPayloadDestination(0, out _));
        Assert.IsFalse(invalid.TryWriteMessage(EntityDespawned.MessageId, default, payload));
        Assert.IsTrue(LfBufferWriter.TryCreate(frame.Slice(3), 0, FixtureMessageLookup.CoreOnly.SchemaHash, FrameIndex,
            out LfBufferWriter writer));
        Assert.IsFalse(writer.TryWriteMessage(EntityDespawned.MessageId, default, new byte[ushort.MaxValue + 1]));
        Assert.IsFalse(writer.TryGetPayloadDestination(EntityDespawned.WireSize + 1, out Span<byte> unavailable));
        Assert.IsTrue(unavailable.IsEmpty);
        Assert.IsTrue(writer.TryGetPayloadDestination(EntityDespawned.WireSize, out Span<byte> payloadDst));
        Assert.AreEqual((int)EntityDespawned.WireSize, payloadDst.Length);
        payloadDst[0] = 0xAB;
        Assert.AreEqual((byte)0xAB, frame[^1]);
        Assert.AreEqual((byte)0xCC, frame[3 + LfWire.FrameHeaderSize]);
        Assert.AreEqual(0u, writer.MessageCount);
        Assert.IsTrue(writer.TryWriteMessage(EntityDespawned.MessageId, default, payload));
        Assert.IsFalse(writer.TryGetPayloadDestination(0, out _));
        Assert.IsFalse(writer.TryWriteMessage(EntityDespawned.MessageId, default, payload));
        Assert.AreEqual(1u, writer.MessageCount);
        Assert.IsTrue(writer.TrySeal(out int length));
        Assert.AreEqual(frame.Length - 3, length);
        Assert.IsFalse(writer.TrySeal(out _));
        Assert.IsFalse(writer.TryWriteMessage(EntityDespawned.MessageId, default, payload));
        Assert.AreEqual((byte)0xCC, frame[2]);

        Assert.IsTrue(LfBufferReader.TryOpen(frame.Slice(3), length, LfBufferDir.Inbound, FixtureMessageLookup.CoreOnly,
            out LfBufferReader reader, out _));
        Assert.IsTrue(reader.TryReadNext(out LfMessageHeader header, out ReadOnlySpan<byte> decoded));
        Assert.AreEqual(EntityDespawned.MessageId, header.MessageId);
        Assert.IsTrue(decoded.SequenceEqual(payload));
        Assert.IsFalse(reader.TryReadNext(out _, out _));
    }

    [TestMethod]
    public void EmptyFrameUsesOnlyFrameHeader()
    {
        Span<byte> frame = stackalloc byte[LfWire.FrameHeaderSize];
        Assert.IsTrue(LfBufferWriter.TryCreate(frame, LfFrameFlags.Outbound, SchemaHash, 0, out LfBufferWriter writer));
        Assert.IsTrue(writer.TrySeal(out int length));
        Assert.AreEqual(LfWire.FrameHeaderSize, length);
        Assert.IsTrue(LfBufferReader.TryOpen(frame, length, LfBufferDir.Outbound, FixtureMessageLookup.All,
            out LfBufferReader reader, out _, expectedMessageCount: 0));
        Assert.AreEqual(0u, reader.Header.PayloadBytes);
        Assert.AreEqual(0u, reader.Header.MessageCount);
        Assert.IsFalse(reader.TryReadNext(out _, out _));
    }

    private static LfBufferReader OpenAndReencodeGoldenFrame(string hex, LfBufferDir direction, LfFrameFlags flags, uint count)
    {
        byte[] golden = Convert.FromHexString(hex);
        byte[] source = new byte[golden.Length + 8];
        golden.CopyTo(source.AsSpan(3));
        Assert.IsTrue(LfBufferReader.TryOpen(source.AsSpan(3), golden.Length, direction, FixtureMessageLookup.All,
            out LfBufferReader reader, out LfFrameError error, expectedMessageCount: count));
        Assert.AreEqual(LfFrameError.None, error);
        Assert.AreEqual(LfWire.Magic, reader.Header.Magic);
        Assert.AreEqual(LfWire.WireVersion, reader.Header.WireVersion);
        Assert.AreEqual(SchemaHash, reader.Header.SchemaHash);
        Assert.AreEqual(FrameIndex, reader.Header.FrameIndex);
        Assert.AreEqual(flags, reader.Header.Flags);
        Assert.AreEqual(direction, reader.Header.Direction);
        Assert.AreEqual(count, reader.Header.MessageCount);
        Assert.AreEqual((uint)(golden.Length - LfWire.FrameHeaderSize), reader.Header.PayloadBytes);
        Assert.AreEqual(0u, reader.Header.Reserved);

        Span<byte> rebuilt = stackalloc byte[golden.Length + 4];
        rebuilt.Fill(0xCC);
        Assert.IsTrue(LfBufferWriter.TryCreate(rebuilt.Slice(3), flags, SchemaHash, FrameIndex, out LfBufferWriter writer));
        LfBufferReader cursor = reader;
        while (cursor.TryReadNext(out LfMessageHeader header, out ReadOnlySpan<byte> payload))
            Assert.IsTrue(writer.TryWriteMessage(header.MessageId, header.Target, payload));
        Assert.AreEqual(count, writer.MessageCount);
        Assert.IsTrue(writer.TrySeal(out int length));
        Assert.AreEqual(golden.Length, length);
        Assert.IsTrue(rebuilt.Slice(3, length).SequenceEqual(golden));
        Assert.AreEqual((byte)0xCC, rebuilt[2]);
        Assert.AreEqual((byte)0xCC, rebuilt[^1]);
        return reader;
    }
}

internal sealed class FixtureMessageLookup : ILfMessageMetaLookup
{
    internal static readonly FixtureMessageLookup All = new(includeOptional: true);
    internal static readonly FixtureMessageLookup CoreOnly = new(includeOptional: false);
    private readonly Dictionary<ushort, LfMessageMeta> _messages = new();
    public ulong SchemaHash { get; }

    private FixtureMessageLookup(bool includeOptional)
    {
        Add(CoreSchema.Messages);
        SchemaHash = LfWire.ComputeCombinedSchemaHash(new[] { (CoreSchema.ModuleName, CoreSchema.SchemaHash) });
        if (!includeOptional)
            return;

        Add(CoreDeterminismSchema.Messages);
        Add(CorePresentationSchema.Messages);
        Add(CoreRealtimeSchema.Messages);
        SchemaHash = FrameTests.SchemaHash;
    }

    private void Add(ReadOnlySpan<LfMessageMeta> messages)
    {
        foreach (var message in messages)
            _messages.Add(message.MessageId, message);
    }

    public bool TryGetMessageMeta(ushort messageId, out LfMessageMeta meta) => _messages.TryGetValue(messageId, out meta);
}

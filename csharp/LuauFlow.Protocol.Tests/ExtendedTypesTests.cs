// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
using System;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.ExtendedTypes;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace LuauFlow.Protocol.Tests;

[TestClass]
public sealed class ExtendedTypesTests
{
    private const string PayloadHex =
        "040302010134120000000000000200FEFF0102000001000000000300020000000000000000" +
        "020003000000FFFFFFFFFFFFFFFF090000001027000000000000";

    [TestMethod]
    public void ThreeLanguagePayloadLayoutAndZeroManagedAllocation()
    {
        var golden = Convert.FromHexString(PayloadHex);
        Span<byte> storage = stackalloc byte[ExtendedEventView.MaxWireSize + 1];
        Span<Observation> items = stackalloc Observation[]
        {
            new() { Detail = new Pair { Code = -2, Result = ActionResult.Failed }, Subject = new LfHandle { Raw = 0x1000002 } },
            new() { Detail = new Pair { Code = 3, Result = ActionResult.Cancelled } },
        };
        Span<LfNameId> keys = stackalloc LfNameId[] { new() { Raw = 3 }, new() { Raw = 9 } };
        Span<LfFixed> values = stackalloc LfFixed[] { new() { Raw = -1 }, new() { Raw = 10000 } };
        var prefix = new ExtendedEventPrefix
        {
            Sequence = 0x01020304, Choice = ExtendedEventPrefixChoiceChoice.MakeNumber(0x1234),
        };
        Assert.IsTrue(ExtendedEventView.TryMeasure(prefix, items, keys, values, out int measured));
        Assert.AreEqual(golden.Length, measured);
        Assert.IsTrue(WriteAndRead(storage.Slice(1), golden, prefix, items, keys, values));

        long before = GC.GetAllocatedBytesForCurrentThread();
        bool ok = true;
        for (int i = 0; i < 1000; ++i)
            ok &= WriteAndRead(storage.Slice(1), golden, prefix, items, keys, values);
        long bytes = GC.GetAllocatedBytesForCurrentThread() - before;
        Assert.IsTrue(ok);
        Assert.AreEqual(0L, bytes);

        storage.Fill(0xEE);
        keys[1] = keys[0];
        Assert.IsFalse(ExtendedEventView.TryWrite(storage, prefix, items, keys, values, out _));
        Assert.AreEqual((byte)0xEE, storage[0]);
        prefix.Choice = ExtendedEventPrefixChoiceChoice.MakeNone();
        Assert.IsTrue(ExtendedEventView.TryWrite(storage, prefix, default, default, default, out int empty));
        Assert.AreEqual((int)ExtendedEventView.MinWireSize, empty);
        Assert.IsTrue(ExtendedEventView.TryOpen(storage.Slice(0, empty), out var emptyView));
        Assert.AreEqual(0, emptyView.ItemsCount);
        Assert.AreEqual(0, emptyView.ParametersCount);
    }

    [TestMethod]
    public void ArrayChoiceRoundTripsAndRejectsOnlyNonzeroPadding()
    {
        var golden = Convert.FromHexString("0403020102341278560000000000000000");
        Span<byte> storage = stackalloc byte[ExtendedEventView.MinWireSize];
        storage.Fill(0xA5);
        ExtendedEventPrefixChoiceChoice.ArrayArray values = default;
        values[0] = 0x1234;
        values[1] = 0x5678;
        var prefix = new ExtendedEventPrefix
        {
            Sequence = 0x01020304, Choice = ExtendedEventPrefixChoiceChoice.MakeArray(values),
        };
        Assert.IsTrue(ExtendedEventView.TryWrite(storage, prefix, default, default, default, out int size));
        Assert.AreEqual(golden.Length, size);
        Assert.IsTrue(storage.SequenceEqual(golden));
        Assert.IsTrue(ExtendedEventView.TryOpen(storage, out var view));
        Assert.IsTrue(view.TryGetChoice(out var choice) && choice.TryGetArray(out values));
        Assert.AreEqual((ushort)0x1234, values[0]);
        Assert.AreEqual((ushort)0x5678, values[1]);
        storage[9] = 1;
        Assert.IsFalse(ExtendedEventView.TryOpen(storage, out _));
    }

    [TestMethod]
    [DataRow(4, "03", 0)]
    [DataRow(4, "023412785601", 0)]
    [DataRow(7, "01", 0)]
    [DataRow(4, "070000000000000000", 0)]
    [DataRow(13, "0300", 0)]
    [DataRow(37, "0300", 0)]
    [DataRow(51, "03000000", 0)]
    [DataRow(51, "02000000", 0)]
    [DataRow(43, "0100000000002000", 0)]
    [DataRow(0, "", -1)]
    public void StructureFailureRejectsEntireFrame(int offset, string replacement, int adjustment)
    {
        byte[] payload = Convert.FromHexString(PayloadHex);
        Convert.FromHexString(replacement).CopyTo(payload.AsSpan(offset));
        Assert.IsFalse(ExtendedEventView.TryOpen(payload.AsSpan(0, payload.Length + adjustment), out _));
        Span<byte> frame = stackalloc byte[256];
        var schema = new ExtendedLookup();
        Assert.IsTrue(LfBufferWriter.TryCreate(frame, 0, schema.SchemaHash, 1, out var writer));
        Assert.IsTrue(writer.TryWriteMessage(EntityDespawned.MessageId, default, new byte[] { 0 }));
        Assert.IsTrue(writer.TryWriteMessage(ExtendedEventView.MessageId, default, payload.AsSpan(0, payload.Length + adjustment)));
        Assert.IsTrue(writer.TrySeal(out int length));
        Assert.IsFalse(LfBufferReader.TryOpen(frame, length, LfBufferDir.Inbound, schema, out var reader, out _));
        Assert.IsFalse(reader.TryReadNext(out _, out _));
    }

    [TestMethod]
    public void ExtraBytesInsidePayloadAndAfterFrameAreRejected()
    {
        var schema = new ExtendedLookup();
        Span<byte> frame = stackalloc byte[256];
        Span<byte> payload = stackalloc byte[ExtendedEventView.MinWireSize + 1];
        payload.Clear();
        Assert.IsFalse(ExtendedEventView.TryOpen(payload, out _));
        Assert.IsTrue(LfBufferWriter.TryCreate(frame, 0, schema.SchemaHash, 1, out var writer));
        Assert.IsTrue(writer.TryWriteMessage(ExtendedEventView.MessageId, default, payload.Slice(0, payload.Length - 1)));
        Assert.IsTrue(writer.TrySeal(out int length));
        LfWire.WriteU32(frame.Slice(24), (uint)(length + 1 - LfWire.FrameHeaderSize));
        Assert.IsFalse(LfBufferReader.TryOpen(frame, length + 1, LfBufferDir.Inbound, schema, out _, out var error));
        Assert.AreEqual(LfFrameError.TrailingBytes, error);
    }

    private static bool WriteAndRead(Span<byte> dst, ReadOnlySpan<byte> golden, ExtendedEventPrefix prefix,
        ReadOnlySpan<Observation> items, ReadOnlySpan<LfNameId> keys, ReadOnlySpan<LfFixed> values) =>
        ExtendedEventView.TryWrite(dst, prefix, items, keys, values, out int size) &&
        dst.Slice(0, size).SequenceEqual(golden) && ExtendedEventView.TryOpen(golden, out var view) &&
        view.TryGetSequence(out uint sequence) && sequence == 0x01020304 &&
        view.TryGetChoice(out var choice) && choice.TryGetNumber(out ushort number) && number == 0x1234 &&
        view.ItemsCount == 2 && view.TryGetItems(0, out var item) && item.Detail.Code == -2 &&
        item.Detail.Result == ActionResult.Failed && item.Subject.Raw == 0x1000002 &&
        view.TryFindParameters(new LfNameId { Raw = 9 }, out var value) && value.Raw == 10000 &&
        !view.TryFindParameters(new LfNameId { Raw = 4 }, out _);

    private sealed class ExtendedLookup : ILfMessageMetaLookup
    {
        public ulong SchemaHash { get; } = LfWire.ComputeCombinedSchemaHash(new[]
        {
            (CoreSchema.ModuleName, CoreSchema.SchemaHash), (ExtendedTypesSchema.ModuleName, ExtendedTypesSchema.SchemaHash),
        });

        public bool TryGetMessageMeta(ushort messageId, out LfMessageMeta meta)
        {
            foreach (var candidate in ExtendedTypesSchema.Messages)
                if (candidate.MessageId == messageId) { meta = candidate; return true; }
            return FixtureMessageLookup.CoreOnly.TryGetMessageMeta(messageId, out meta);
        }
    }
}

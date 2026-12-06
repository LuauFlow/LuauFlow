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
public sealed class GeneratedMessageTests
{
    private const uint Token = 0x12345678;
    private static readonly LfNameId Name = new() { Raw = Token };
    private static readonly LfHandle HostHandle = new() { Raw = 0xA75B123456654321 };
    private static readonly LfHandle Entity = new() { Raw = HostHandle.EntityId };
    private static readonly LfVec3f Position = new() { X = 1.25f, Y = -2.5f, Z = 3.75f };
    private static readonly LfFixedVec3 FixedPosition = new()
    {
        X = new LfFixed { Raw = 1 },
        Y = new LfFixed { Raw = LfFixed.MinRaw },
        Z = new LfFixed { Raw = LfFixed.MaxRaw },
    };

    private delegate bool PayloadReader<T>(ReadOnlySpan<byte> payload, out T value);
    private delegate bool PayloadWriter(Span<byte> payload);

    [TestMethod]
    public void CoreMessagesMatchGoldenPayloads()
    {
        var spawned = new EntitySpawned { Script = Name, SpawnFlags = 0xAB987654, Seed = 0xF1E2D3C4, HostEpoch = 0xDDEE };
        Verify(spawned, EntitySpawned.TryRead, spawned.TryWrite, "78563412547698ABC4D3E2F1EEDD");
        var despawned = new EntityDespawned { Reason = 0xBC };
        Verify(despawned, EntityDespawned.TryRead, despawned.TryWrite, "BC");
        var migrated = new HostMigrated
        {
            PrevHost = 0xA7, NewHost = 0x7A, PrevEpoch = 0x1234, NewEpoch = 0x5678,
            ActiveToken = Token, HandoffPolicy = MigrationHandoffPolicy.Reemit,
        };
        Verify(migrated, HostMigrated.TryRead, migrated.TryWrite, "A77A341278567856341202");
        var done = new ActionDone { Token = Token, HostEpoch = 0x5678, Result = ActionResult.Interrupted };
        Verify(done, ActionDone.TryRead, done.TryWrite, "78563412785603");
        var perceived = new Perceived { Other = HostHandle, Sense = 0x7C, Gained = 1 };
        Verify(perceived, Perceived.TryRead, perceived.TryWrite, "2143655634125BA77C01");
        var signal = new Signal { Name = Name, Param = -123456789, Other = HostHandle };
        Verify(signal, Signal.TryRead, signal.TryWrite, "78563412EB32A4F82143655634125BA7");
        var cancel = new CancelAction { Token = Token };
        Verify(cancel, CancelAction.TryRead, cancel.TryWrite, "78563412");
        var request = new RequestDespawn { Reason = 0xB4 };
        Verify(request, RequestDespawn.TryRead, request.TryWrite, "B4");
        var emit = new EmitSignal { Name = Name, Param = -987654321, Other = Entity };
        Verify(emit, EmitSignal.TryRead, emit.TryWrite, "785634124F9721C52143655634120000");
        var state = new DebugStateChanged { From = Name, To = new() { Raw = 0x89ABCDEF }, Event = new() { Raw = 0xCAFED00D } };
        Verify(state, DebugStateChanged.TryRead, state.TryWrite, "78563412EFCDAB890DD0FECA");
        var log = new DebugLog { Level = 0x11, Text = Name, Value = new() { Raw = 1 } };
        Verify(log, DebugLog.TryRead, log.TryWrite, "11785634120100000000000000");
    }

    [TestMethod]
    public void PresentationMessagesMatchGoldenPayloads()
    {
        var state = new SetSyncedState
        {
            StateFlags = StateFlags.Moving | StateFlags.Interacting, Stance = 2,
            ActionId = 3, ActionCounter = 4, Reserved = 5, LookAt = Entity,
        };
        Verify(state, SetSyncedState.TryRead, state.TryWrite, "09000000020304052143655634120000");
        var play = new PlayAction { Token = 0xAB987654, Action = Name, PlayRateMilli = 0xBEEE };
        Verify(play, PlayAction.TryRead, play.TryWrite, "547698AB78563412EEBE");
    }

    [TestMethod]
    public void RealtimeMessagesMatchGoldenPayloads()
    {
        var damaged = new Damaged { Instigator = HostHandle, Amount = 1.25f, DamageType = Name };
        Verify(damaged, Damaged.TryRead, damaged.TryWrite, "2143655634125BA70000A03F78563412");
        var command = new InputCommand { Command = Name, Axis = Position, Pressed = 1 };
        Verify(command, InputCommand.TryRead, command.TryWrite, "785634120000A03F000020C00000704001");
        var movement = new MovementEvent { Kind = 0x3A, Speed = -2.5f };
        Verify(movement, MovementEvent.TryRead, movement.TryWrite, "3A000020C0");
        var move = new MoveTo { Token = Token, Goal = Position, AcceptRadius = 0.5f, SpeedMode = 0x24 };
        Verify(move, MoveTo.TryRead, move.TryWrite, "785634120000A03F000020C0000070400000003F24");
        var moveToEntity = new MoveToEntity { Token = Token, GoalEntity = Entity, AcceptRadius = 0.5f, SpeedMode = 0x24 };
        Verify(moveToEntity, MoveToEntity.TryRead, moveToEntity.TryWrite, "7856341221436556341200000000003F24");
        Verify(new StopMove(), StopMove.TryRead, new StopMove().TryWrite, "");
    }

    [TestMethod]
    public void DeterminismMessagesMatchGoldenPayloads()
    {
        var damaged = new DamagedFixed { Instigator = HostHandle, Amount = new() { Raw = LfFixed.MinRaw + 1 }, DamageType = Name };
        Verify(damaged, DamagedFixed.TryRead, damaged.TryWrite, "2143655634125BA7010000000000E0FF78563412");
        var command = new InputCommandFixed { Command = Name, Axis = FixedPosition, Pressed = 1 };
        Verify(command, InputCommandFixed.TryRead, command.TryWrite, "785634120100000000000000000000000000E0FF000000000000200001");
        var move = new MoveToFixed
        {
            Token = Token, Goal = FixedPosition, AcceptRadius = new() { Raw = LfFixed.MinRaw + 1 }, SpeedMode = 0x24,
        };
        Verify(move, MoveToFixed.TryRead, move.TryWrite, "785634120100000000000000000000000000E0FF0000000000002000010000000000E0FF24");
        var moveToEntity = new MoveToEntityFixed
        {
            Token = Token, GoalEntity = Entity, AcceptRadius = new() { Raw = LfFixed.MaxRaw }, SpeedMode = 0x24,
        };
        Verify(moveToEntity, MoveToEntityFixed.TryRead, moveToEntity.TryWrite, "785634122143655634120000000000000000200024");
        Verify(new StopMoveFixed(), StopMoveFixed.TryRead, new StopMoveFixed().TryWrite, "");
    }

    private static void Verify<T>(T expected, PayloadReader<T> read, PayloadWriter write, string goldenHex) where T : struct
    {
        string name = typeof(T).Name;
        int wireSize = (ushort)typeof(T).GetField("WireSize")!.GetRawConstantValue()!;
        byte[] golden = Convert.FromHexString(goldenHex);
        Assert.AreEqual(golden.Length, wireSize, name);
        Assert.AreEqual(Math.Max(1, wireSize), Marshal.SizeOf<T>(), name);

        Span<byte> buffer = stackalloc byte[wireSize + 4];
        buffer.Fill(0xCC);
        Span<byte> payload = buffer.Slice(3, wireSize);
        Assert.IsTrue(write(payload), name);
        Assert.IsTrue(payload.SequenceEqual(golden), name);
        Assert.IsTrue(read(payload, out T decoded), name);
        Assert.AreEqual(expected, decoded, name);

        Assert.IsTrue(write(buffer.Slice(3)), name);
        Assert.IsTrue(payload.SequenceEqual(golden), name);
        Assert.IsFalse(read(buffer.Slice(3), out _), name);
        if (wireSize > 0)
        {
            Assert.IsFalse(read(payload.Slice(1), out _), name);
            Assert.IsFalse(write(payload.Slice(1)), name);
        }

        Assert.AreEqual((byte)0xCC, buffer[2], name);
        Assert.AreEqual((byte)0xCC, buffer[^1], name);
        Assert.IsTrue(payload.SequenceEqual(golden), name);
    }
}

-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Wire = require("@luauflow/wire")
local Schema = require("@luauflow/schema")
local Step = require("@luauflow/step")
local Core = require("@luauflow-gen/Core.buffer.gen")
local Det = require("@luauflow-gen/CoreDeterminism.buffer.gen")
local Presentation = require("@luauflow-gen/CorePresentation.buffer.gen")
local Realtime = require("@luauflow-gen/CoreRealtime.buffer.gen")

local odd = buffer.fromstring(cppFrame)
local frame = buffer.create(buffer.len(odd) - 1)
buffer.copy(frame, 0, odd, 1)
local frameIndex = 0xFFFFFFFE
local count, stop = Schema.assertFrame(frame, frameIndex)
assert(count == 3 and stop == buffer.len(frame))
local id, size, target, host, payloadOffset = Wire.readMessage(odd, 33, stop + 1)
local subject = 0x123456654321
assert(id == Core.Id.EntitySpawned and target == subject and host == 0xA7)
local spawn = {}
assert(Core.read_EntitySpawned(odd, payloadOffset, size, spawn))
assert(spawn.Script == 0x12345678 and spawn.HostEpoch == 0xDDEE)
assert(spawn.SpawnFlags == 0xAB987654 and spawn.Seed == 0xF1E2D3C4)

id, size, target, host, payloadOffset = Wire.readMessage(odd, payloadOffset + size, stop + 1)
local damaged = {}
assert(id == Det.Id.DamagedFixed and target == subject and host == 0xA7)
assert(Det.read_DamagedFixed(odd, payloadOffset, size, damaged))
assert(damaged.Instigator == subject and damaged.Amount == -9007199254740991)
assert(damaged.DamageType == spawn.Script)

id, size, target, host, payloadOffset = Wire.readMessage(odd, payloadOffset + size, stop + 1)
local movement = {}
assert(id == Realtime.Id.MovementEvent and target == 0 and host == 0)
assert(Realtime.read_MovementEvent(odd, payloadOffset, size, movement))
assert(movement.Kind == 0x3A and movement.Speed == -2.5 and payloadOffset + size == stop + 1)

local truncated = buffer.create(stop - 1)
buffer.copy(truncated, 0, frame, 0, stop - 1)
assert(not pcall(Schema.assertFrame, truncated, frameIndex))
assert(not pcall(Wire.readFrame, frame, 0, stop + 1))
buffer.writeu32(frame, 20, 2)
assert(not pcall(Schema.assertFrame, frame, frameIndex))
buffer.writeu32(frame, 20, 3)
for _, invalidId in ipairs({ 0xFFFF, Core.Id.CancelAction, Core.Id.EntityDespawned }) do
    buffer.writeu16(frame, 32, invalidId)
    assert(not pcall(Schema.assertFrame, frame, frameIndex))
end
buffer.writeu16(frame, 32, Core.Id.EntitySpawned)
buffer.writeu16(frame, 6, 1)
assert(not pcall(Schema.assertFrame, frame, frameIndex))

local scratch = buffer.create(9)
for _, vector in ipairs(fixedVectors) do
    local bytes = buffer.fromstring(vector[1])
    local ok, raw = pcall(Wire.readFixed, bytes, 1)
    local expected = vector[2]
    if expected == false then
        assert(not ok)
    else
        assert(ok and raw == expected)
        Wire.writeFixed(scratch, 1, raw)
        assert(buffer.tostring(scratch) == vector[1])
    end
end
local lastEntityId = 0xFFFFFFFFFFFF
Wire.writeHandle(scratch, 1, lastEntityId)
assert(Wire.readHandle(scratch, 1) == lastEntityId and buffer.readu16(scratch, 7) == 0)
buffer.writeu16(scratch, 7, 0xA75B)
assert(Wire.readHandle(scratch, 1) == lastEntityId)
assert(not pcall(Wire.writeHandle, scratch, 1, lastEntityId + 1))

Step.onPostStep(function()
    assert(Det.write_MoveToEntityFixed(Wire.out, subject, spawn.Script, damaged.Instigator, 9007199254740992, 36))
    assert(Presentation.write_SetSyncedState(Wire.out, subject, 9, 2, 3, 4, 5, subject))
    assert(Det.write_StopMoveFixed(Wire.out, subject))
    assert(Core.write_DebugLog(Wire.out, 0, 17, spawn.Script, 1))
    buffer.writeu16(Wire.out.buf, 6, 5)
end)

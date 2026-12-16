-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Ext = require("@acceptance/ExtendedTypes.buffer.gen")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Schema = require("@luauflow/schema")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")

-- A caller built against the original one-message module still passes its old list.
Schema.register(Ext, { "ExtendedEvent" })
local merged = Schema.build({ Core, Ext })
assert(merged.meta[Ext.Id.ExtendedContainers] == Ext.Meta[Ext.Id.ExtendedContainers])
local boot = require("@luauflow/boot")
local observation = LF.name("ExtendedObservation")
local script = LF.name("ExtendedWait")
local payload = Ext.new_ExtendedIntent()

local function checkBadFrame()
    local protocols = { Core, Ext }
    if boot.modules.CoreDeterminism then table.insert(protocols, boot.modules.CoreDeterminism) end
    local registry = Schema.build(protocols)
    local inbound, outbound = buffer.create(128), buffer.create(128)
    local writer = Wire.newWriter(nil)

    local function writeSpawn(target)
        Wire.bind(writer, inbound, registry.lo, registry.hi, 0, 0)
        local _, offset = Wire.reserve(writer, Core.Id.EntitySpawned, 14, target)
        buffer.writeu8(inbound, offset - 1, 1)
        buffer.writeu32(inbound, offset, script)
        buffer.writeu16(inbound, offset + 12, 1)
        Wire.commit(writer, 14)
    end

    writeSpawn(1000)
    Wire.finish(writer)
    Step.stepOnce(inbound, outbound, 0, 0)
    local spawned = assert(Entity.find(1000), "Valid spawn was not dispatched")
    assert(spawned.hostEpoch == 1 and not spawned._faulted)
    HFSM.despawn(spawned)

    writeSpawn(1001)
    local _, at = Wire.reserve(writer, Ext.Id.ExtendedEvent, 17, 1001)
    buffer.writeu8(inbound, at + 4, 255)
    Wire.commit(writer, 17)
    Wire.finish(writer)
    local ok, message = pcall(Step.stepOnce, inbound, outbound, 0, 0)
    assert(not ok and string.find(tostring(message), "Invalid inbound payload", 1, true))
    assert(Entity.find(1001) == nil, "Corrupt frame dispatched its first message")
end

local function checkArrayPreflight()
    local grows = 0
    local writer = Wire.newWriter(nil)
    writer.grow = function(cursor, required)
        grows += 1
        local grown = buffer.create(required)
        buffer.copy(grown, 0, writer.buf, 0, cursor)
        return grown, required
    end
    local malformed = {
        Token = 1, Choice = { Tag = 0 },
        Items = setmetatable({ Values = {} }, { __index = function() error("Unexpected metamethod") end }),
        Parameters = { Count = 0, Keys = {}, Values = {} },
    }
    local fixed, handles, codes = {-9007199254740992, 9007199254740992}, {1, 0}, {1, 65535}
    local sparse = setmetatable({1}, { __index = function() error("Unexpected metamethod") end })
    for _, capacity in ipairs({Wire.FrameSize, 128}) do
        local original = buffer.create(capacity)
        buffer.fill(original, 0, 0xA5)
        Wire.bind(writer, original, 0, 0, 0, 1)
        local bytes = buffer.tostring(original)
        assert(not Ext.write_ExtendedIntent(writer, 1, malformed))
        assert(not Ext.write_FixedArrayIntent(writer, 1, {0, 9007199254740994}, handles, codes))
        assert(not Ext.write_FixedArrayIntent(writer, 1, fixed, {1, 281474976710656}, codes))
        assert(not Ext.write_FixedArrayIntent(writer, 1, fixed, handles, {0, 3 / 2}))
        assert(not Ext.write_FixedArrayIntent(writer, 1, fixed, handles, {0, 65536}))
        assert(not Ext.write_FixedArrayIntent(writer, 1, fixed, handles, {0, 1, 2}))
        assert(not Ext.write_FixedArrayIntent(writer, 1, fixed, handles, sparse))
        assert(not Ext.write_StructArrayIntent(writer, 1, { Records = {{ Amount = 0 }, { Amount = "bad" }} }))
        assert(writer.cursor == Wire.FrameSize and writer.count == 0 and writer.buf == original)
        assert(buffer.tostring(original) == bytes and grows == 0)
    end
    Wire.bind(writer, buffer.create(Wire.FrameSize), 0, 0, 0, 1)
    assert(Ext.write_FixedArrayIntent(writer, 1, fixed, handles, codes))
    assert(grows == 1 and writer.count == 1)

    local dirty = buffer.create(128)
    buffer.fill(dirty, 0, 0xA5)
    Wire.bind(writer, dirty, 0, 0, 0, 1)
    local array = Ext.new_ExtendedIntent()
    array.Token, array.Choice = 1, { Tag = 2, Value = {0x1234, 0x5678} }
    assert(Ext.write_ExtendedIntent(writer, 1, array))
    local _, size, _, _, offset = Wire.readMessage(dirty, Wire.FrameSize, writer.cursor)
    assert(buffer.readu16(dirty, offset + 7) == 0x5678)
    assert(Ext.validate_ExtendedIntent(dirty, offset, size))
    buffer.writeu8(dirty, offset + 9, 1)
    assert(not Ext.validate_ExtendedIntent(dirty, offset, size))
end

local function runLarge(ctx)
    assert(next(ctx._waitWirePayloads) == nil, "Unexpected snapshot before waiting")
    local firstItem
    for _, expected in ipairs({0, 2, 0, 2}) do
        local event = assert(Scheduler.waitEvent(ctx, "LargeEvent"))
        assert(event.Items.Count == expected and #event.Items.Values == expected)
        assert(#event.Items._cache == (if firstItem then 2 else expected))
        if expected == 2 then
            assert(event.Items.Values[2].Detail.Code == 3)
            assert(not firstItem or event.Items.Values[1] == firstItem)
            firstItem = event.Items.Values[1]
            table.freeze(firstItem.Detail)
            table.freeze(event.Items.Values)
            event.Items._cache = false
            event.Items.Count = "damaged"
        end
        assert(LF.emitSignal(ctx, observation, expected))
    end
end

local function emit(ctx, token, event)
    payload.Token, payload.Choice = token, event.Choice
    payload.Items, payload.Parameters = event.Items, event.Parameters
    return Ext.write_ExtendedIntent(Wire.out, ctx.id, payload)
end

local function run(ctx)
    if ctx.spawnFlags == 4 then
        runLarge(ctx)
        return
    end
    while true do
        local event = assert(Scheduler.waitEvent(ctx, "ExtendedEvent"))
        if ctx.spawnFlags == 1 then
            local expectedCount = (LF.frame() + ctx.id) % 2 * 2
            assert(event.Items.Count == expectedCount and #event.Items.Values == expectedCount)
            assert(event.Parameters.Count == expectedCount and #event.Parameters.Keys == expectedCount)
            if expectedCount == 2 then
                assert(event.Items.Values[1].Detail.Code == -2 and event.Items.Values[2].Detail.Code == 3)
                assert(event.Choice.Tag == 1 and event.Choice.Value == 0x1234)
                assert(event.Parameters.Values[2] == 10000 and event.Parameters.Keys[1] == 3)
            else
                assert(event.Choice.Tag == 0 and event.Choice.Value == nil)
            end
            assert(LF.emitSignal(ctx, observation, event.Sequence))
        elseif ctx.spawnFlags == 2 then
            local result, token = Scheduler.runAction(ctx, emit, nil, event)
            assert(result == Core.ActionResult.Failed and token ~= 0)
            assert(LF.emitSignal(ctx, observation, result))
        elseif ctx.spawnFlags == 3 then
            assert(LF.emitSignal(ctx, observation, -1))
            local result, token = Scheduler.runAction(ctx, emit, nil, event)
            assert(result == Core.ActionResult.Failed and token == 0 and not ctx._pendingAction.active)
            assert(LF.emitSignal(ctx, observation, 0))
        else
            payload.Token, payload.Choice = event.Sequence, event.Choice
            payload.Items, payload.Parameters = event.Items, event.Parameters
            assert(Ext.write_ExtendedIntent(Wire.out, ctx.id, payload))
        end
    end
end

local function onLarge(ctx, event)
    assert(event.injected == nil and event.Items.Count == #event.Items.Values)
    if event.Items.Count > 0 then
        assert(event.Items.Values[1].Detail.Code == -2)
        event.injected = true
        table.freeze(event.Items.Values[1].Detail)
        event.Items.Values = event
        event.Items._cache = false
    end
end

HFSM.register(script, HFSM.define({
    name = "ExtendedWait", initial = "Live", stateNames = { "Live" },
    states = { Live = { run = run, on = { LargeEvent = onLarge }, eventNames = { "LargeEvent" } } },
}))

checkBadFrame()
checkArrayPreflight()

return boot

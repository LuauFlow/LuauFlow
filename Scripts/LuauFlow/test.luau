--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Schema = require("@luauflow/schema")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local Host = require("@luauflow/host")
local Ordered = require("@luauflow/ordered")

local Test = {}
local MockHost = {}
MockHost.__index = MockHost

export type Case = { name: string, run: () -> () }
export type Message = { id: number, target: number, payload: number, size: number, buf: buffer }
type MockState = {
    inbound: Wire.Writer,
    outbound: buffer,
    coroutine: thread,
    registry: Schema.Registry,
    entities: { [number]: boolean },
    targets: { number },
    frame: number,
    maxBytes: number,
    growths: number,
    rejects: number,
    bytes: number,
    count: number,
    previousGrow: Host.Grow?,
}
export type MockHost = typeof(setmetatable({} :: MockState, MockHost))
local active: MockHost? = nil

function Test.equal(actual: any, expected: any)
    assert(actual == expected, string.format("Expected %s, got %s", tostring(expected), tostring(actual)))
end

function Test.run(cases: { Case }): number
    local count = 0
    for _, case in ipairs(cases) do
        local ok, message = (pcall :: any)(case.run)
        if not ok then
            error(case.name .. ": " .. tostring(message), 0)
        end
        count += 1
    end
    return count
end

function Test.mockHost(modules: { [string]: Schema.Protocol }?, maxBytes: number?): MockHost
    assert(not active, "Close the active MockHost before starting another")
    local protocols: { Schema.Protocol } = {}
    if modules then
        for _, name in ipairs(Ordered.keys(modules)) do
            local protocol = modules[name]
            assert(name == protocol.Module, "Protocol module name mismatch")
            table.insert(protocols, protocol)
        end
    else
        protocols[1] = Core :: any
    end
    local schema = Schema.build(protocols)
    local thread = coroutine.create(Step.stepLoop)
    local host = setmetatable({
        inbound = Wire.newWriter(nil), outbound = buffer.create(Wire.FrameSize),
        coroutine = thread, registry = schema, entities = {}, targets = {},
        frame = 1, maxBytes = maxBytes or 4096, growths = 0, rejects = 0,
        bytes = 0, count = 0, previousGrow = Wire.out.grow,
    }, MockHost) :: MockHost
    Step.configure(schema, nil)
    Wire.bind(host.inbound, buffer.create(8192), schema.lo, schema.hi, host.frame, 0)
    assert(coroutine.resume(thread))
    Wire.out.grow = function(cursor, required)
        if required > host.maxBytes then
            host.rejects += 1
            return nil, 0
        end
        local cap = math.min(host.maxBytes, math.max(required, buffer.len(host.outbound) * 2))
        local grown = buffer.create(cap)
        buffer.copy(grown, 0, host.outbound, 0, cursor)
        host.outbound = grown
        host.growths += 1
        return grown, cap
    end
    active = host
    return host
end

function MockHost.reserve(self: MockHost, id: number, target: number, hostType: number?, payloadSize: number?): (buffer, number)
    local meta = self.registry.meta[id]
    assert(meta and meta.Dir == "in", "MockHost requires an inbound message")
    local size = payloadSize or meta.MinWireSize
    assert(size >= meta.MinWireSize and size <= meta.MaxWireSize, "Invalid test payload size")
    local b, offset = Wire.reserve(self.inbound, id, size, target)
    assert(b, "Mock inbound is full")
    buffer.writeu8(b, offset - 1, hostType or 1)
    Wire.commit(self.inbound, size)
    return b, offset
end

function MockHost.spawn(self: MockHost, target: number, script: number, epoch: number?, hostType: number?)
    local b, o = self:reserve(Core.Id.EntitySpawned, target, hostType)
    buffer.writeu32(b, o, script)
    buffer.writeu32(b, o + 4, 0)
    buffer.writeu32(b, o + 8, 0)
    buffer.writeu16(b, o + 12, epoch or 1)
    if self.entities[target] == nil then
        table.insert(self.targets, target)
    end
    self.entities[target] = true
end

function MockHost.despawn(self: MockHost, target: number)
    if not self.entities[target] then
        return
    end
    local b, o = self:reserve(Core.Id.EntityDespawned, target)
    buffer.writeu8(b, o, 0)
    self.entities[target] = false
end

function MockHost.migrate(self: MockHost, target: number, oldHost: number, newHost: number, oldEpoch: number, newEpoch: number, token: number, policy: number)
    local b, o = self:reserve(Core.Id.HostMigrated, target, newHost)
    buffer.writeu8(b, o, oldHost)
    buffer.writeu8(b, o + 1, newHost)
    buffer.writeu16(b, o + 2, oldEpoch)
    buffer.writeu16(b, o + 4, newEpoch)
    buffer.writeu32(b, o + 6, token)
    buffer.writeu8(b, o + 10, policy)
end

function MockHost.actionDone(self: MockHost, target: number, token: number, epoch: number, result: number)
    local b, o = self:reserve(Core.Id.ActionDone, target)
    buffer.writeu32(b, o, token)
    buffer.writeu16(b, o + 4, epoch)
    buffer.writeu8(b, o + 6, result)
end

function MockHost.signal(self: MockHost, target: number, name: number, param: number, other: number?)
    local b, o = self:reserve(Core.Id.Signal, target)
    buffer.writeu32(b, o, name)
    buffer.writei32(b, o + 4, param)
    Wire.writeHandle(b, o + 8, other or 0)
end

function MockHost.step(self: MockHost, dt: number?): (number, number)
    assert(active == self, "MockHost is closed")
    Wire.finish(self.inbound)
    self.outbound = buffer.create(Wire.FrameSize)
    local ok, bytes, count = coroutine.resume(self.coroutine, self.inbound.buf, self.outbound, dt or 1, self.frame)
    assert(ok, tostring(bytes))
    self.bytes, self.count = bytes, count
    self.frame += 1
    Wire.bind(self.inbound, self.inbound.buf, self.registry.lo, self.registry.hi, self.frame, 0)
    return bytes, count
end

function MockHost.messages(self: MockHost): { Message }
    local result = {}
    local count, stop = Wire.readFrame(self.outbound, 1, self.bytes)
    local cursor = Wire.FrameSize
    for _ = 1, count do
        local id, size, target, _, offset = Wire.readMessage(self.outbound, cursor, stop)
        table.insert(result, { id = id, target = target, payload = offset, size = size, buf = self.outbound })
        cursor = offset + size
    end
    assert(cursor == stop)
    return result
end

function MockHost.close(self: MockHost)
    assert(active == self, "MockHost is closed")
    self.maxBytes = 8192
    local ok, message = true, nil
    if coroutine.status(self.coroutine) ~= "dead" then
        ok, message = (pcall :: any)(function()
            for _, target in ipairs(self.targets) do
                self:despawn(target)
            end
            self:step(0)
            self:step(0)
        end)
        coroutine.close(self.coroutine)
    end
    for _, target in ipairs(self.targets) do
        local ctx = Entity.find(target)
        if ctx then
            HFSM.despawn(ctx)
        end
    end
    Wire.out.grow = self.previousGrow
    Schema.activate(nil)
    active = nil
    if not ok then
        error(message, 0)
    end
end

return Test

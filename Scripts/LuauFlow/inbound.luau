--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Debug = require("@luauflow/debug")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local Host = require("@luauflow/host")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Schema = require("@luauflow/schema")
local Wire = require("@luauflow/wire")

local Inbound = {}
type Context = Entity.EntityContext
type Payload = Entity.Payload
type Read = (buffer, number, number, Payload) -> boolean
type Reader = {
    name: string,
    nameId: number,
    read: Read,
    payload: Payload,
    fields: { string },
    indexed: boolean,
}
export type Readers = { [number]: Reader }

local readers: Readers = {}
local resolveHandle: Host.Resolve? = nil
local missingMachine: Entity.Machine = {
    name = "",
    initial = { nameId = 0, path = "", depth = 1 },
    states = {},
}

local function readerFor(protocol: Schema.Protocol, name: string): Read
    local read = (protocol :: any)["read_" .. name]
    assert(type(read) == "function", "Missing inbound reader: " .. name)
    return read
end

function Inbound.configure(registry: Schema.Registry, resolve: Host.Resolve?)
    resolveHandle = resolve
    table.clear(readers)
    for _, message in ipairs(registry.inbound) do
        local name = message.name
        local read = readerFor(registry.modules[message.moduleName], name)
        local fields: { string } = {}
        -- Generated readers assign each field in wire order. Record the keys on
        -- the first decode, including arrays initialized by the reader.
        local payload: Payload = {}
        setmetatable(payload, {
            __newindex = function(target, key, value)
                table.insert(fields, key)
                rawset(target, key, value)
            end,
        })
        readers[message.id] = {
            name = name, nameId = LF.name(name), read = read, payload = payload :: any, fields = fields, indexed = false,
        }
    end
end

function Inbound.prepareReload(registry: Schema.Registry, protocols: { [string]: Schema.Protocol }): Readers
    local nextReaders = table.clone(readers)
    for _, message in ipairs(registry.inbound) do
        local protocol = protocols[message.moduleName]
        if protocol then
            local reader = table.clone(readers[message.id])
            reader.read = readerFor(protocol, message.name)
            nextReaders[message.id] = reader
        end
    end
    return nextReaders
end

function Inbound.commitReload(nextReaders: Readers)
    readers = nextReaders
end

local function handleFor(id: number, epoch: number): any
    if resolveHandle then
        local handle, resolvedEpoch = resolveHandle(id)
        if handle ~= nil and resolvedEpoch == epoch then
            return handle
        end
    end
    -- The host registry can already be past this event's epoch in a migration
    -- chain. The stable EntityId is also accepted by the native query ABI.
    return id
end

local function spawn(id: number, host: number, payload: Payload)
    local machine = HFSM.machine(payload.Script)
    local epoch = payload.HostEpoch
    local ctx = Entity.create(id, handleFor(id, epoch), host, epoch, machine or missingMachine, payload.SpawnFlags, payload.Seed, payload.Script)
    if not machine then
        HFSM.fault(ctx, "Unknown entity script")
    else
        local ok, message = Debug.protect(HFSM.spawn, ctx)
        if not ok then
            HFSM.fault(ctx, message)
        end
    end
end

local function migrate(ctx: Context, reader: Reader, payload: Payload)
    local prevHost, newHost = payload.PrevHost, payload.NewHost
    local prevEpoch, newEpoch = payload.PrevEpoch, payload.NewEpoch
    local activeToken, handoffPolicy = payload.ActiveToken, payload.HandoffPolicy
    -- The native queue may coalesce several rebinds into a single event.
    assert(prevHost == ctx.host and prevEpoch == ctx.hostEpoch and newEpoch ~= 0, "Invalid HostMigrated chain")
    ctx.host, ctx.hostEpoch, ctx.handle = newHost, newEpoch, handleFor(ctx.id, newEpoch)
    -- Presentation and other extensions must invalidate the old target even
    -- when the entity is faulted or the migration causes the state to exit.
    if not ctx._faulted then
        local ok, message = Debug.protect(HFSM.dispatch, ctx, reader.name, payload, reader.nameId, reader.fields, true)
        if ok then
            Scheduler.migrate(ctx, activeToken, prevEpoch, newEpoch, handoffPolicy)
        else
            HFSM.fault(ctx, message)
        end
    end
    Entity.migrated(ctx)
end

local function dispatch(ctx: Context, id: number, reader: Reader, payload: Payload)
    if id == Core.Id.HostMigrated then
        migrate(ctx, reader, payload)
    elseif not ctx._faulted then
        if id == Core.Id.ActionDone then
            Scheduler.actionDone(ctx, payload.Token, payload.HostEpoch, payload.Result)
        else
            local eventId = if id == Core.Id.Signal then payload.Name else reader.nameId
            HFSM.dispatch(ctx, reader.name, payload, eventId, reader.fields, true)
        end
    end
end

function Inbound.dispatchAll(inbound: buffer, count: number, stop: number)
    local cursor = Wire.FrameSize
    for _ = 1, count do
        local id, size, target, host, offset = Wire.readMessage(inbound, cursor, stop)
        local reader = readers[id]
        assert(reader, "No reader for inbound message")
        local payload = reader.payload
        assert(reader.read(inbound, offset, size, payload), "Invalid inbound payload")
        if not reader.indexed then
            setmetatable(payload, nil)
            reader.indexed = true
        end
        if id == Core.Id.EntitySpawned then
            spawn(target, host, payload)
        else
            local ctx = Entity.find(target)
            if ctx then
                if id == Core.Id.EntityDespawned then
                    HFSM.despawn(ctx)
                else
                    local ok, message = Debug.protect(dispatch, ctx, id, reader, payload)
                    if not ok then
                        HFSM.fault(ctx, message)
                    end
                end
            end
        end
        cursor = offset + size
    end
end

return Inbound

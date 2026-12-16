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
local Shape = require("@luauflow/wire_shape")
local Wire = require("@luauflow/wire")

local Inbound = {}
type Context = Entity.EntityContext
type Payload = Entity.Payload
type Read = (buffer, number, number, Payload, boolean?) -> boolean
type Reader = {
    name: string,
    nameId: number,
    meta: Shape.Meta,
    read: Read,
    payload: Payload,
    handlerSlot: Entity.WireSlot?,
}
type Readers = { [number]: Reader }
type TerminalFallback = { modulePath: string, writer: Entity.TerminalWriter, result: any }
type TerminalFallbacks = { ids: { number }, byId: { [number]: TerminalFallback } }
type Reload = {
    candidateFallbacks: TerminalFallbacks,
    preparedFallbacks: TerminalFallbacks?,
    preparedReaders: Readers?,
}

local readers: Readers = {}
local terminalFallbacks: TerminalFallbacks = { ids = {}, byId = {} }
local reload: Reload? = nil
local resolveHandle: Host.Resolve? = nil
local missingMachine: Entity.Machine = {
    name = "",
    initial = { nameId = 0, path = "", depth = 1 },
    states = {},
}

local function addTerminalFallback(target: TerminalFallbacks, messageId: number, fallback: TerminalFallback)
    assert(not target.byId[messageId], "Duplicate terminal fallback registration")
    target.byId[messageId] = fallback
    table.insert(target.ids, messageId)
end

-- Host startup messages establish the contract even for entities that faulted at spawn.
function Inbound.registerTerminalFallback(messageId: number, writer: Entity.TerminalWriter, result: any)
    local modulePath, candidate = Host.moduleScope()
    local target = if candidate then assert(reload).candidateFallbacks else terminalFallbacks
    addTerminalFallback(target, messageId, { modulePath = modulePath or "", writer = writer, result = result })
end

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
        local meta, nameId = registry.meta[message.id], LF.name(name)
        local nested = false
        for _, field in ipairs(meta.Fields) do
            if field.Fields or field.Element or field.Branches or field.Kind == "fvec3" then
                nested = true
                break
            end
        end
        readers[message.id] = { name = name, nameId = nameId, meta = meta,
            read = readerFor(registry.modules[message.moduleName], name), payload = {},
            handlerSlot = if nested then { values = {} } else nil }
    end
end

local function prepareReaders(registry: Schema.Registry, protocols: { [string]: Schema.Protocol }): Readers
    local nextReaders = table.clone(readers)
    for _, message in ipairs(registry.inbound) do
        local protocol = protocols[message.moduleName]
        if protocol then
            local reader = table.clone(readers[message.id])
            reader.meta = protocol.Meta[message.id]
            reader.read = readerFor(protocol, message.name)
            nextReaders[message.id] = reader
        end
    end
    return nextReaders
end

function Inbound.beginReload()
    reload = { candidateFallbacks = { ids = {}, byId = {} } }
end

function Inbound.prepareReload(reloaded: { [string]: boolean }, registry: Schema.Registry?, protocols: { [string]: Schema.Protocol }?)
    local transaction = assert(reload)
    local nextFallbacks: TerminalFallbacks = { ids = {}, byId = {} }
    for _, messageId in ipairs(terminalFallbacks.ids) do
        local fallback = terminalFallbacks.byId[messageId]
        if not reloaded[fallback.modulePath] then
            addTerminalFallback(nextFallbacks, messageId, fallback)
        end
    end
    local candidate = transaction.candidateFallbacks
    for _, messageId in ipairs(candidate.ids) do
        addTerminalFallback(nextFallbacks, messageId, candidate.byId[messageId])
    end
    transaction.preparedFallbacks = nextFallbacks
    if registry and protocols then
        transaction.preparedReaders = prepareReaders(registry, protocols)
    end
end

function Inbound.commitReload()
    local transaction = assert(reload)
    -- Existing entity slots retain their captured writers until their queued terminal flushes.
    terminalFallbacks = assert(transaction.preparedFallbacks)
    readers = transaction.preparedReaders or readers
    reload = nil
end

function Inbound.abortReload()
    reload = nil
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
        local ok, message = Debug.protect(HFSM.dispatch, ctx, reader.name, payload, reader.nameId, nil, reader.meta)
        if ok then
            Scheduler.migrate(ctx, activeToken, prevEpoch, newEpoch, handoffPolicy)
        else
            HFSM.fault(ctx, message)
        end
    end
    Entity.migrated(ctx)
end

local function readRow(id: number, inbound: buffer, offset: number, size: number, dst: Payload): boolean
    local reader = readers[id]
    if not reader.handlerSlot then table.clear(dst) end
    return reader.read(inbound, offset, size, dst, true)
end

local bindBatch = if Host.bindings then Host.bindings.native.bindBatchDriver else nil
local runBatch = if bindBatch then bindBatch(readRow, Wire.out) else nil

local function tryBatch(inbound: buffer, cursor: number, remaining: number, id: number, target: number, reader: Reader): number
    if id == Core.Id.EntitySpawned or id == Core.Id.EntityDespawned or id == Core.Id.ActionDone or
        id == Core.Id.HostMigrated or terminalFallbacks.byId[id] then return 0 end
    local ctx = Entity.find(target)
    if not ctx or ctx._faulted or ctx._dead or ctx._despawning or ctx.machine.onDespawn then return 0 end
    local node = ctx.active[#ctx.active]
    local handler = if node and node.batches then node.batches[reader.name] else nil
    if not handler or not node.resolved or type(node.resolved[reader.name]) ~= "function" then return 0 end
    local wait = rawget(ctx, "_wait")
    local terminal = rawget(ctx, "_pendingTerminal")
    local action = rawget(ctx, "_pendingAction")
    if (wait and wait.state == "Event") or (terminal and (terminal.fallback or terminal.writer or terminal.delivered))
        or (action and action.onDone) or type(rawget(ctx, "_resumeKind")) == "function" then return 0 end

    HFSM.beginBatch(ctx)
    local consumed, ok, result = runBatch(inbound, cursor, remaining, ctx, handler, ctx.hostEpoch, id, target)
    HFSM.endBatch(ctx, ok, result)
    return consumed or 0
end

function Inbound.dispatchAll(inbound: buffer, count: number, stop: number)
    local cursor = Wire.FrameSize
    local batches = count > 1 and runBatch and HFSM.batchesEnabled()
    local remaining = count
    while remaining > 0 do
        -- Schema.assertFrame has checked every boundary before the first handler.
        local id = buffer.readu16(inbound, cursor)
        local size = buffer.readu16(inbound, cursor + 2)
        local target = buffer.readu32(inbound, cursor + 4) + buffer.readu16(inbound, cursor + 8) * 4294967296
        local offset = cursor + Wire.MessageSize
        assert(offset <= stop and size <= stop - offset, "Truncated inbound payload")
        local reader = readers[id]
        assert(reader, "No reader for inbound message")
        if batches and remaining > 1 then
            local consumed = tryBatch(inbound, cursor, remaining, id, target, reader)
            if consumed > 0 then
                cursor += consumed * (Wire.MessageSize + size)
                remaining -= consumed
                continue
            end
        end
        remaining -= 1
        -- Flat messages reuse a cleared root. Nested decoder tables stay private.
        local payload = reader.payload
        if not reader.handlerSlot then
            if table.isfrozen(payload) or getmetatable(payload :: any) ~= nil then
                payload = {}
                reader.payload = payload
            else
                table.clear(payload)
            end
        end
        assert(reader.read(inbound, offset, size, payload, true), "Invalid inbound payload")
        if id == Core.Id.EntitySpawned then
            spawn(target, buffer.readu8(inbound, cursor + 11), payload)
        else
            local ctx = Entity.find(target)
            if ctx then
                if id == Core.Id.EntityDespawned then
                    HFSM.despawn(ctx)
                else
                    local fallback = terminalFallbacks.byId[id]
                    if fallback then
                        Entity.setTerminalFallback(ctx, fallback.writer, fallback.result)
                    end
                    local ok, message = true, nil :: any
                    if id == Core.Id.HostMigrated then
                        ok, message = Debug.protect(migrate, ctx, reader, payload)
                    elseif not rawget(ctx, "_faulted") then
                        if id == Core.Id.ActionDone then
                            ok, message = (pcall :: any)(Scheduler.actionDone, ctx, payload.Token, payload.HostEpoch, payload.Result)
                        else
                            local eventId = if id == Core.Id.Signal then payload.Name else reader.nameId
                            ok, message = Debug.protect(HFSM.dispatch, ctx, reader.name, payload, eventId, nil, reader.meta, nil, reader.handlerSlot)
                        end
                    end
                    if not ok then HFSM.fault(ctx, message) end
                end
            end
        end
        cursor = offset + size
    end
end

return Inbound

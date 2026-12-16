--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Debug = require("@luauflow/debug")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local Host = require("@luauflow/host")
local LF = require("@luauflow/core")
local Mapping = require("@luauflow/mapping")
local Scheduler = require("@luauflow/scheduler")
local Schema = require("@luauflow/schema")
local Shape = require("@luauflow/wire_shape")
local Wire = require("@luauflow/wire")

local Inbound = { driverVersion = 704 }
if Host.bindings and Host.bindings.native.driverVersion ~= nil then
    assert(Host.bindings.native.driverVersion == Inbound.driverVersion,
        "LuauFlow framework driver mismatch. Synchronize scripts and native library together.")
end
type Context = Entity.EntityContext
type Payload = Entity.Payload
type Read = (buffer, number, number, Payload, boolean?) -> boolean
type Reader = {
    name: string,
    nameId: number,
    meta: Shape.Meta,
    read: Read,
    payload: Payload,
    event: boolean,
    generated: boolean,
    fieldCount: number,
    handlerSlot: Entity.WireSlot?,
}
type Readers = { [number]: Reader }
type TerminalFallback = { modulePath: string, writer: Entity.TerminalWriter, result: any }
type TerminalFallbacks = { ids: { number }, byId: { [number]: TerminalFallback } }
type MappingRegistry = {
    catalog: Mapping.Catalog,
    plans: { [Mapping.Spec]: Mapping.Plan },
    programs: { [Mapping.Spec]: any },
}
local maps: MappingRegistry = { catalog = {}, plans = {}, programs = {} }
local bindMap = if Host.bindings then Host.bindings.native.bindMappingDriver else nil
local compileMap, runMap = nil :: any, nil :: any
if bindMap then compileMap, runMap = bindMap(Wire.out) end

type Reload = {
    maps: MappingRegistry?,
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

local function prepareMaps(list: { Entity.MapBinding })
    if #list == 0 then return end
    local compiler = require("@luauflow/mapping_compiler")
    local target = if reload then assert(reload.maps) else maps
    local compiled: { Mapping.Plan } = {}
    local programs: { any } = {}
    for i, item in ipairs(list) do
        local plan = compiler.compile(item.spec, item.event, target.catalog)
        compiled[i] = plan
        if compileMap and plan.standard then
            programs[i] = compileMap(plan.input, plan.output, plan.ops)
        end
    end
    for i, item in ipairs(list) do
        target.plans[item.spec] = compiled[i]
        target.programs[item.spec] = programs[i]
    end
end

local function reference(spec: Mapping.Spec, entity: number, payload: Payload)
    maps.plans[spec].run(entity, payload)
end

function Inbound.configure(registry: Schema.Registry, resolve: Host.Resolve?)
    maps = { catalog = Mapping.catalog(registry, nil), plans = {}, programs = {} }
    HFSM.configureMappings(prepareMaps, reference)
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
        local descriptor = maps.catalog[message.id]
        readers[message.id] = { name = name, nameId = nameId, meta = meta,
            read = readerFor(registry.modules[message.moduleName], name), payload = {},
            event = message.id ~= Core.Id.EntitySpawned and message.id ~= Core.Id.EntityDespawned
                and message.id ~= Core.Id.HostMigrated and message.id ~= Core.Id.ActionDone,
            generated = not Wire.deterministic and descriptor ~= nil and rawequal(descriptor.fn, descriptor.original),
            fieldCount = #meta.Fields,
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
            local desc = assert(assert(reload).maps).catalog[message.id]
            reader.generated = not Wire.deterministic and desc ~= nil and rawequal(reader.read, desc.original)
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
    transaction.maps = { catalog = if registry then Mapping.catalog(registry, protocols) else maps.catalog, plans = {}, programs = {} }
    if registry and protocols then
        transaction.preparedReaders = prepareReaders(registry, protocols)
    end
end

function Inbound.commitReload()
    local transaction = assert(reload)
    -- Existing entity slots retain their captured writers until their queued terminal flushes.
    terminalFallbacks = assert(transaction.preparedFallbacks)
    readers = transaction.preparedReaders or readers
    maps = assert(transaction.maps)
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

local runBatch = HFSM.bindBatchDriver(readRow, Wire.out)

local resetFlat = if Host.bindings then Host.bindings.native.resetFlatPayload else nil
local function canGroup(ctx: Context): boolean
    local machine = rawget(ctx, "machine")
    if rawget(ctx, "_dead") or rawget(ctx, "_despawning") or type(machine) ~= "table"
        or rawget(machine, "onDespawn") then return false end
    local terminal = rawget(ctx, "_pendingTerminal")
    local action = rawget(ctx, "_pendingAction")
    return not ((terminal and (type(terminal) ~= "table" or rawget(terminal, "fallback")
            or rawget(terminal, "writer") or rawget(terminal, "delivered")))
        or (action and (type(action) ~= "table" or rawget(action, "onDone")))
        or type(rawget(ctx, "_resumeKind")) == "function")
end

function Inbound.dispatchAll(inbound: buffer, count: number, stop: number)
    HFSM.assertOutsideBatch()
    local cursor = Wire.FrameSize
    local remaining = count
    local entities = Entity.live()
    while remaining > 0 do
        local id = buffer.readu16(inbound, cursor)
        local size = buffer.readu16(inbound, cursor + 2)
        local target = buffer.readu32(inbound, cursor + 4) + buffer.readu16(inbound, cursor + 8) * 4294967296
        local offset = cursor + Wire.MessageSize
        assert(offset <= stop and size <= stop - offset, "Truncated inbound payload")
        local reader = readers[id]
        assert(reader, "No reader for inbound message")
        local ctx = if id == Core.Id.EntitySpawned then nil else entities[target]
        local fallback = terminalFallbacks.byId[id]
        local direct: Entity.EventHandler? = nil
        if reader.event and not fallback and ctx and not rawget(ctx, "_faulted") then
            -- The leaf and wait can both change as a result of the previous row.
            local active = rawget(ctx, "active")
            local leaf = if type(active) == "table" and getmetatable(active :: any) == nil then active[#active] else nil
            local events = if type(leaf) == "table" then rawget(leaf, "events") else nil
            if type(events) == "table" then
                local plan = rawget(events, reader.name) :: Entity.EventPlan?
                local wait = rawget(ctx, "_wait")
                if not wait or (type(wait) == "table" and rawget(wait, "state") ~= "Event") then
                    if not plan and reader.generated then
                        -- No callback can change the consumer within this contiguous run.
                        -- Compare the complete header, including the high host bits.
                        local key = buffer.readu32(inbound, cursor)
                        local lo = buffer.readu32(inbound, cursor + 4)
                        local hi = buffer.readu32(inbound, cursor + 8)
                        local stride = Wire.MessageSize + size
                        repeat
                            cursor += stride
                            remaining -= 1
                        until remaining == 0 or cursor + stride > stop or buffer.readu32(inbound, cursor) ~= key
                            or buffer.readu32(inbound, cursor + 4) ~= lo or buffer.readu32(inbound, cursor + 8) ~= hi
                        continue
                    end
                    if type(plan) == "table" and table.isfrozen(plan) and getmetatable(plan :: any) == nil then
                        if runMap and reader.generated and type(plan.handler) == "table" then
                            local program = maps.programs[plan.handler]
                            if program and plan.handler.input == id and canGroup(ctx) then
                                local used, failed = runMap(program, inbound, cursor, remaining, target, rawget(ctx, "hostEpoch"))
                                if used and used > 0 then
                                    if failed then HFSM.fault(ctx, "Message mapping failed") end
                                    cursor += used * (Wire.MessageSize + size)
                                    remaining -= used
                                    continue
                                end
                            end
                        end
                        if plan.batch and runBatch and remaining > 1 and canGroup(ctx) then
                            local n = runBatch(inbound, cursor, remaining, ctx, plan.batch, ctx.hostEpoch, id, target)
                            if n > 0 then
                                cursor += n * (Wire.MessageSize + size)
                                remaining -= n
                                continue
                            end
                        end
                        if reader.generated and not reader.handlerSlot and type(plan.handler) == "function" then
                            direct = plan.handler
                        end
                    end
                end
            end
        end
        remaining -= 1
        local payload = reader.payload
        if not reader.handlerSlot then
            if resetFlat then
                payload = resetFlat(payload, reader.fieldCount)
                reader.payload = payload
            elseif table.isfrozen(payload) or getmetatable(payload :: any) ~= nil or #(payload :: any) > 64 then
                payload = {}
                reader.payload = payload
            else
                table.clear(payload)
            end
        end
        assert(reader.read(inbound, offset, size, payload, true), "Invalid inbound payload")
        if direct and ctx then
            local eventId = if id == Core.Id.Signal then payload.Name else reader.nameId
            local ok, value = (pcall :: any)(direct, ctx, payload)
            if ok and value then
                ok, value = Debug.protect(HFSM.transition, ctx, value, eventId)
            end
            if not ok then HFSM.fault(ctx, value) end
        elseif id == Core.Id.EntitySpawned then
            spawn(target, buffer.readu8(inbound, cursor + 11), payload)
        elseif ctx then
            if id == Core.Id.EntityDespawned then
                HFSM.despawn(ctx)
            else
                if fallback then Entity.setTerminalFallback(ctx, fallback.writer, fallback.result) end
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
        cursor = offset + size
    end
end

return Inbound

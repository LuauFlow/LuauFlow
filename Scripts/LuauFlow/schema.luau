--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Wire = require("@luauflow/wire")
local Shape = require("@luauflow/wire_shape")
local Ordered = require("@luauflow/ordered")
local Host = require("@luauflow/host")

local Schema = {}
local U32 = 4294967296

export type MessageMeta = Shape.Meta
export type Protocol = {
    Module: string,
    SchemaHashLo: number,
    SchemaHashHi: number,
    Id: { [string]: number },
    Meta: { [number]: MessageMeta },
}
export type Registry = {
    modules: { [string]: Protocol },
    meta: { [number]: MessageMeta },
    inbound: { { id: number, name: string, moduleName: string } },
    lo: number,
    hi: number,
}

local registered: { [string]: Protocol } = {}
local registeredNames: { [string]: { string } } = {}
local active: Registry? = nil
-- The generated tables are keyed by name and ID. Index the built-in schemas
-- here so their generated output can also be used in the deterministic VM.
local builtinNames: { [string]: { string } } = {
    Core = {
        "EntitySpawned", "EntityDespawned", "HostMigrated", "ActionDone", "Perceived", "Signal",
        "CancelAction", "RequestDespawn", "EmitSignal", "DebugStateChanged", "DebugLog",
    },
    CorePresentation = { "SetSyncedState", "PlayAction" },
    CoreRealtime = { "Damaged", "InputCommand", "MovementEvent", "MoveTo", "MoveToEntity", "StopMove" },
    CoreDeterminism = { "DamagedFixed", "InputCommandFixed", "MoveToFixed", "MoveToEntityFixed", "StopMoveFixed" },
}

function Schema.register(protocol: Protocol, messageNames: { string }?)
    local _, candidate = Host.moduleScope()
    if candidate then
        local current = if active then active.modules[protocol.Module] else nil
        assert(current and current.SchemaHashLo == protocol.SchemaHashLo and current.SchemaHashHi == protocol.SchemaHashHi,
            "Protocol registration changes require a restart")
        return
    end
    assert(not active and not registered[protocol.Module], "Protocol registration is already closed or duplicated")
    registered[protocol.Module] = protocol
    if messageNames then
        registeredNames[protocol.Module] = table.freeze(table.clone(messageNames))
    end
end

function Schema.registered(name: string): Protocol?
    return registered[name]
end

local exported: { [string]: Protocol }? = nil

function Schema.activate(registry: Registry?)
    active = registry
    exported = nil
end

function Schema.exportedModules(): { [string]: Protocol }
    if not exported then
        exported = table.freeze(table.clone(assert(active).modules))
    end
    return exported :: { [string]: Protocol }
end

function Schema.protocol(name: string): Protocol?
    return if active then active.modules[name] else nil
end

function Schema.core(): typeof(Core)
    return (Schema.protocol("Core") :: any) or Core
end

function Schema.prepareReload(protocols: { Protocol }): { [string]: Protocol }
    local byName: { [string]: Protocol } = {}
    for _, protocol in ipairs(protocols) do
        local name = protocol.Module
        local current = Schema.protocol(name)
        if current then
            assert(not byName[name] and current.SchemaHashLo == protocol.SchemaHashLo
                and current.SchemaHashHi == protocol.SchemaHashHi, "Invalid protocol reload")
            byName[name] = protocol
        end
    end
    return byName
end

function Schema.commitReload(protocols: { Protocol })
    if #protocols > 0 then exported = nil end
    local registry = active
    for _, protocol in ipairs(protocols) do
        local name = protocol.Module
        if registry and registry.modules[name] then
            registry.modules[name] = protocol
            for _, entry in ipairs(registry.inbound) do
                if entry.moduleName == name then registry.meta[entry.id] = protocol.Meta[entry.id] end
            end
        end
        if registered[name] then
            registered[name] = protocol
        end
    end
end

function Schema.build(protocols: { Protocol }): Registry
    local modules: { [string]: Protocol } = {}
    local names: { string } = {}
    local meta: { [number]: MessageMeta } = {}
    local inbound = {}
    for _, protocol in ipairs(protocols) do
        local name = protocol.Module
        assert(not modules[name], "Duplicate protocol module")
        modules[name] = protocol
        table.insert(names, name)
        for _, message in ipairs(Ordered.keys(protocol.Id, builtinNames[name] or registeredNames[name])) do
            local id = protocol.Id[message]
            local entry = protocol.Meta[id]
            assert(entry and id == entry.MessageId and not meta[id], "Missing or conflicting message metadata")
            meta[id] = entry
            if entry.Dir == "in" then
                table.insert(inbound, { id = id, name = message, moduleName = name })
            end
        end
    end
    assert(modules.Core, "Core protocol is required")
    table.sort(inbound, function(a, b) return a.id < b.id end)
    table.sort(names)
    local lo, hi = 0x84222325, 0xCBF29CE4
    for _, name in ipairs(names) do
        local protocol = modules[name]
        local line = string.format("%s=%08X%08X\n", name, protocol.SchemaHashHi, protocol.SchemaHashLo)
        for i = 1, #line do
            lo = bit32.bxor(lo, string.byte(line, i))
            -- The FNV prime is 1099511628211. All intermediate integers fit in a double.
            local product = lo * 435
            hi = (hi * 435 + lo * 256 + math.floor(product / U32)) % U32
            lo = product % U32
        end
    end
    return { modules = modules, meta = meta, inbound = inbound, lo = lo, hi = hi }
end

function Schema.assertFrame(inbound: buffer, expectedFrame: number?): (number, number)
    local registry = active
    assert(registry, "No active schema")
    local count, stop, lo, hi, frame = Wire.readFrame(inbound, 0)
    assert(lo == registry.lo and hi == registry.hi, "Inbound SchemaHash mismatch")
    assert(expectedFrame == nil or frame == expectedFrame, "Inbound frame index mismatch")
    local cursor = Wire.FrameSize
    for _ = 1, count do
        local id, size, _, _, offset = Wire.readMessage(inbound, cursor, stop)
        local meta = registry.meta[id]
        assert(meta and meta.Dir == "in" and size >= meta.MinWireSize and size <= meta.MaxWireSize,
            "Invalid inbound message metadata")
        assert(Shape.validate(meta, inbound, offset, size), "Invalid inbound payload")
        cursor = offset + size
    end
    assert(cursor == stop, "Trailing inbound frame bytes")
    return count, stop
end

return Schema

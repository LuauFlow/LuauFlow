--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Entity = require("@luauflow/entity")
local Host = require("@luauflow/host")
local Ordered = require("@luauflow/ordered")
local Shape = require("@luauflow/wire_shape")

local Snapshot = {}
type Node = Entity.PayloadCopy
type Children = { [any]: Node }
export type Description = {
    fields: { string }?,
    children: { [string]: Description }?,
    element: Description?,
}

local dense = if Host.bindings then Host.bindings.native.isDenseArray else nil

function Snapshot.new(): Node
    return { values = {}, children = {}, keys = {} }
end

-- Keep storage by field position, not by arbitrary user keys. The keys themselves
-- are part of the snapshot, so waking a waiter cannot consult a mutated descriptor.
function Snapshot.clear(node: Node)
    for i = 1, #node.keys do
        local child = node.children[i]
        if child then Snapshot.clear(child) end
    end
    table.clear(node.keys)
    node.values = Entity.resetPayload(node.values)
end

local function keysFor(node: Node, src: { [any]: any }, fields: { any }?, nested: boolean)
    local keys = node.keys
    table.clear(keys)
    if fields then
        table.move(fields, 1, rawlen(fields), 1, keys)
    elseif Ordered.hasLegacyEnumeration then
        Ordered.keys(src, nil, keys)
    else
        assert(nested and dense and dense(src), "Deterministic payload dictionaries require ordered fields")
        for i = 1, rawlen(src) do keys[i] = i end
    end
end

local function copy(dst: { [any]: any }, children: Children, src: { [any]: any }, keys: { any },
    shape: Description?, captured: Children?, path: { any }?)
    if rawequal(dst, src) then return end
    table.clear(dst)
    if path then
        for _, ancestor in ipairs(path) do
            assert(not rawequal(ancestor, src), "Cyclic event payload")
        end
        table.insert(path, src)
    end
    for i, key in ipairs(keys) do
        assert(type(key) == "string" or type(key) == "number", "Unsupported event payload key")
        local value = rawget(src, key)
        local kind = type(value)
        if kind == "table" then
            local child = children[i]
            if not child then
                child = Snapshot.new()
                children[i] = child
            end
            if table.isfrozen(child.values) or getmetatable(child.values :: any) ~= nil then
                child.values = {}
            end
            local saved = if captured then captured[i] else nil
            local description = if not shape then nil elseif type(key) == "number" then shape.element
                elseif shape.children then shape.children[key] else nil
            keysFor(child, value :: { [any]: any }, if saved then saved.keys elseif description then description.fields else nil, true)
            copy(child.values, child.children, value :: { [any]: any }, child.keys, description, if saved then saved.children else nil, path)
            value = child.values
        else
            assert(kind == "nil" or kind == "number" or kind == "string" or kind == "boolean" or kind == "vector",
                "Unsupported event payload value")
        end
        dst[key] = value
    end
    if path then path[#path] = nil end
end

function Snapshot.capture(node: Node, path: { any }, src: Entity.Payload, fields: { string }?, shape: Description?)
    keysFor(node, src, fields or (if shape then shape.fields else nil), false)
    copy(node.values, node.children, src, node.keys, shape, nil, path)
end

function Snapshot.wire(slot: Entity.WireSlot, meta: Shape.Meta, src: Entity.Payload): Entity.Payload
    slot.values = Entity.resetPayload(slot.values)
    Shape.copy(meta.Fields, slot.values, src, slot)
    return slot.values
end

function Snapshot.forWait(ctx: Entity.EntityContext, src: Entity.Payload, fields: { string }?,
    meta: Shape.Meta?, captured: Node?): Entity.Payload
    if meta then
        local slots = ctx._waitWirePayloads
        local id = meta.MessageId
        local value = slots[id]
        value = if value then Entity.resetPayload(value) else {}
        slots[id] = value
        local storage = ctx._waitWireStorage[id]
        if not storage then
            storage = {}
            ctx._waitWireStorage[id] = storage
        end
        Shape.copy(meta.Fields, value, src, storage)
        return value
    end
    if captured then
        copy(ctx._waitPayload, ctx._waitPayloadChildren, src, captured.keys, nil, captured.children, nil)
    else
        -- Direct non-wire dispatch has no queued work item.
        local cache = ctx._directSnapshot
        keysFor(cache, src, fields, false)
        copy(ctx._waitPayload, ctx._waitPayloadChildren, src, cache.keys, nil, nil, cache.values)
    end
    return ctx._waitPayload
end

return Snapshot

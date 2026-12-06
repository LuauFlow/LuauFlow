--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Ordered = {}

local visit = (table :: any).foreach
local empty: { any } = {}
local collecting = empty
local function collect(key: any)
    table.insert(collecting, key)
end

local function less(a: any, b: any): boolean
    local left, right = type(a), type(b)
    if left ~= right then
        return left < right
    end
    return a < b
end

function Ordered.keys<K, V>(dictionary: { [K]: V }, names: { K }?, reuse: { K }?): { K }
    if names then
        return names
    end
    -- The ordinary VM still accepts dictionary definitions. The deterministic VM
    -- removes this API, so its callers supply their key lists explicitly.
    assert(visit, "Deterministic dictionaries require an ordered key list")
    local keys = reuse or {}
    table.clear(keys)
    collecting = keys
    visit(dictionary, collect)
    collecting = empty
    table.sort(keys, less)
    return keys
end

Ordered.hasLegacyEnumeration = visit ~= nil

return Ordered

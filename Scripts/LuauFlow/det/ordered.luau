--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Ordered = {}

export type Map<K, V> = { keys: { K }, values: { [K]: V } }

function Ordered.new<K, V>(): Map<K, V>
    return { keys = {}, values = {} }
end

local function less(a: any, b: any): boolean
    if type(a) ~= type(b) then
        return type(a) == "number"
    end
    return a < b
end

local function lowerBound<K>(keys: { K }, key: K): number
    local first, last = 1, #keys + 1
    while first < last do
        local middle = (first + last) // 2
        if less(keys[middle], key) then
            first = middle + 1
        else
            last = middle
        end
    end
    return first
end

function Ordered.set<K, V>(map: Map<K, V>, key: K, value: V)
    assert(type(key) == "string" or (type(key) == "number" and key == key), "Expected a string or number key")
    assert(value ~= nil, "Ordered.set requires a non-nil value")
    if map.values[key] == nil then
        table.insert(map.keys, lowerBound(map.keys, key), key)
    end
    map.values[key] = value
end

function Ordered.get<K, V>(map: Map<K, V>, key: K): V?
    return map.values[key]
end

function Ordered.delete<K, V>(map: Map<K, V>, key: K): boolean
    if map.values[key] == nil then
        return false
    end
    table.remove(map.keys, lowerBound(map.keys, key))
    map.values[key] = nil
    return true
end

function Ordered.clear<K, V>(map: Map<K, V>)
    table.clear(map.keys)
    table.clear(map.values)
end

function Ordered.size<K, V>(map: Map<K, V>): number
    return #map.keys
end

local function advance<K, V>(map: Map<K, V>, previous: K?): (K?, V?)
    local index = 1
    if previous ~= nil then
        index = lowerBound(map.keys, previous)
        if map.keys[index] == previous then
            index += 1
        end
    end
    local key = map.keys[index]
    if key == nil then
        return nil, nil
    end
    return key, map.values[key]
end

-- A shared iterator function and the existing map serve every traversal, including nested loops.
-- Numbers sort before strings, then keys use their natural ordering.
function Ordered.iter<K, V>(map: Map<K, V>): ((Map<K, V>, K?) -> (K?, V?), Map<K, V>, nil)
    return advance :: any, map, nil
end

return table.freeze(Ordered)

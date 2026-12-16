--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Schema = require("@luauflow/schema")
local Shape = require("@luauflow/wire_shape")
local Wire = require("@luauflow/wire")

local Mapping = {}
local tag = table.freeze({})
local arithmetic = table.freeze({})
export type Spec = { input: number, output: number, fields: Shape.Payload, tag: {} }
export type Operation = { target: string, kind: string, index: number, source: string?, constant: any, delta: number? }
export type Plan = {
    input: number, output: number, standard: boolean, ops: { Operation },
    run: (number, Shape.Payload) -> (),
}
type Message = { name: string, meta: Shape.Meta, fn: any, original: any }
export type Catalog = { [number]: Message }

function Mapping.map(input: number, output: number, fields: Shape.Payload): Spec
    assert(Wire.validScalar("u16", input) and Wire.validScalar("u16", output), "Invalid mapping message ID")
    assert(type(fields) == "table" and getmetatable(fields :: any) == nil, "Expected plain field mapping")
    return table.freeze({ input = input, output = output, fields = table.freeze(table.clone(fields)), tag = tag })
end

local function offsetI32(source: string, value: number, sign: number)
    assert(type(source) == "string" and Wire.validScalar("i32", value), "Invalid i32 operand")
    return table.freeze({ tag = arithmetic, source = source, sign = sign, operand = value })
end

function Mapping.addI32(source: string, value: number) return offsetI32(source, value, 1) end
function Mapping.subI32(source: string, value: number) return offsetI32(source, value, -1) end

function Mapping.catalog(registry: Schema.Registry, replacements: { [string]: Schema.Protocol }?): Catalog
    local result: Catalog = {}
    for _, entry in ipairs(registry.messages) do
        local protocol: any = (if replacements then replacements[entry.moduleName] else nil)
            or registry.modules[entry.moduleName]
        local functions = rawget(protocol, "MapFunctions")
        if functions and rawget(functions, entry.id) then
            local meta = protocol.Meta[entry.id]
            local prefix = if meta.Dir == "in" then "read_" else "write_"
            result[entry.id] = { name = entry.name, meta = meta,
                fn = rawget(protocol, prefix .. entry.name), original = rawget(functions, entry.id) }
        end
    end
    return result
end

function Mapping.isSpec(value: any): boolean
    return rawequal(rawget(value, "tag"), tag)
end

function Mapping.isArithmetic(value: any): boolean
    return rawequal(rawget(value, "tag"), arithmetic)
end

return table.freeze(Mapping)

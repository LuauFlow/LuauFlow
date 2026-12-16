--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Host = require("@luauflow/host")
local Ordered = require("@luauflow/ordered")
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

local function fieldIndex(meta: Shape.Meta, name: string): number
    for i, field in ipairs(meta.Fields) do
        if field.Name == name then return i end
    end
    error("Unknown mapping source: " .. name, 0)
end

function Mapping.compile(spec: Spec, name: string, catalog: Catalog): Plan
    assert(getmetatable(spec :: any) == nil and table.isfrozen(spec) and rawequal(rawget(spec, "tag"), tag)
        and type(spec.fields) == "table" and table.isfrozen(spec.fields) and getmetatable(spec.fields :: any) == nil,
        "Invalid mapping declaration")
    local input, output = catalog[spec.input], catalog[spec.output]
    assert(input and output and input.name == name and input.meta.Dir == "in" and output.meta.Dir == "out"
        and type(input.fn) == "function" and type(output.fn) == "function"
        and not (input.meta.HasAsyncToken or output.meta.HasAsyncToken or input.meta.Extended or output.meta.Extended),
        "Ineligible mapping message or direction")
    local fields = table.clone(spec.fields)
    local ops: { Operation } = {}
    for i, dst in ipairs(output.meta.Fields) do
        local value = rawget(fields, dst.Name)
        assert(value ~= nil, "Missing mapping field: " .. dst.Name)
        fields[dst.Name] = nil
        local index, delta = 0, nil :: number?
        if type(value) == "string" then
            index = fieldIndex(input.meta, value)
        elseif type(value) == "table" then
            local source, sign, operand = rawget(value, "source"), rawget(value, "sign"), rawget(value, "operand")
            assert(rawequal(rawget(value, "tag"), arithmetic) and table.isfrozen(value)
                and getmetatable(value :: any) == nil and dst.Kind == "i32" and type(source) == "string"
                and (sign == 1 or sign == -1) and Wire.validScalar("i32", operand), "Invalid mapping arithmetic")
            index, delta = fieldIndex(input.meta, source), (sign :: number) * (operand :: number)
        else
            assert(Wire.validScalar(dst.Kind, value, dst.Required), "Invalid mapping constant")
            if dst.Kind == "f32" or dst.Kind == "f64" then
                local checked = value
                if dst.Kind == "f32" then
                    local probe = buffer.create(4)
                    buffer.writef32(probe, 0, value)
                    checked = buffer.readf32(probe, 0)
                end
                assert(checked > -math.huge and checked < math.huge, "Invalid floating point constant")
                value = checked
            end
        end
        local source = if index > 0 then input.meta.Fields[index] else nil
        assert(not source or (source.Kind == dst.Kind and (not dst.Required or source.Required)),
            "Incompatible mapping types or required handle")
        ops[i] = table.freeze({ target = dst.Name, kind = dst.Kind, index = index, source = if source then source.Name else nil,
            constant = if source then nil else value, delta = delta })
    end
    local dense = if Host.bindings then Host.bindings.native.isDenseArray else nil
    assert(if dense then rawlen(fields :: any) == 0 and dense(fields) else #Ordered.keys(fields) == 0,
        "Unknown mapping destination")
    table.freeze(ops)
    -- Match BufferGen's wide-message calling convention without building a row table per event.
    local wide = #ops > 64
    local args: any = if wide then {} else table.create(#ops)
    local writer = output.fn
    local function run(target: number, payload: Shape.Payload)
        for i, op in ipairs(ops) do
            local v = if op.source then rawget(payload, op.source) else op.constant
            local field = output.meta.Fields[i]
            if op.delta then
                assert(Wire.validScalar("i32", v), "Invalid arithmetic input")
                v += op.delta
            end
            if field.Kind == "handle" and v == nil and not field.Required then v = 0 end
            assert(Wire.validScalar(field.Kind, v, field.Required), "Invalid mapping result")
            if wide then args[op.target] = v else args[i] = v end
        end
        if wide then
            assert(writer(Wire.out, target, args), "Mapping write failed")
        else
            assert(writer(Wire.out, target, table.unpack(args, 1, #ops)), "Mapping write failed")
        end
    end
    return table.freeze({ input = spec.input, output = spec.output, run = run, ops = ops,
        standard = rawequal(input.fn, input.original) and rawequal(output.fn, output.original) })
end

return table.freeze(Mapping)

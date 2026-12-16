--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Wire = require("@luauflow/wire")

local Shape = {}

export type Payload = { [string]: any }
export type Field = {
    Name: string,
    Kind: string,
    Offset: number,
    Width: number,
    Stride: number?,
    Required: boolean?,
    Count: number?,
    Fields: { Field }?,
    Branches: { [number]: Field }?,
    Element: Field?,
    Key: Field?,
}
export type Meta = {
    MessageId: number,
    Dir: string,
    PrefixSize: number,
    MinWireSize: number,
    MaxWireSize: number,
    HasAsyncToken: boolean,
    TokenOffset: number,
    DispatchMode: string,
    Extended: boolean,
    Fields: { Field },
}

local readers: { [string]: (buffer, number) -> any } = {
    bool = Wire.readBool, handle = Wire.readHandle, fixed = Wire.readFixed, vec3 = Wire.readVec3,
    name = buffer.readu32, i8 = buffer.readi8, i16 = buffer.readi16, i32 = buffer.readi32,
    u8 = buffer.readu8, u16 = buffer.readu16, u32 = buffer.readu32, f32 = buffer.readf32, f64 = buffer.readf64,
}
local writers: { [string]: (buffer, number, any) -> () } = {
    bool = Wire.writeBool, handle = Wire.writeHandle, fixed = Wire.writeFixed, vec3 = Wire.writeVec3,
    name = buffer.writeu32, i8 = buffer.writei8, i16 = buffer.writei16, i32 = buffer.writei32,
    u8 = buffer.writeu8, u16 = buffer.writeu16, u32 = buffer.writeu32, f32 = buffer.writef32, f64 = buffer.writef64,
}
local function validBytes(field: Field, b: buffer, offset: number): boolean
    if field.Fields then
        for _, member in ipairs(field.Fields) do
            if not validBytes(member, b, offset + member.Offset) then return false end
        end
    elseif field.Branches then
        local branch = field.Branches[buffer.readu8(b, offset)]
        if not branch or not validBytes(branch, b, offset + 1) then return false end
        for i = offset + 1 + branch.Width, offset + field.Width - 1 do
            if buffer.readu8(b, i) ~= 0 then return false end
        end
    elseif field.Element then
        local stride = field.Stride :: number
        for i = 0, (field.Count :: number) - 1 do
            if not validBytes(field.Element, b, offset + i * stride) then return false end
        end
    elseif field.Kind == "fixed" then
        return Wire.validEncodedFixed(b, offset)
    elseif field.Kind == "fvec3" then
        return Wire.validEncodedFixed(b, offset) and Wire.validEncodedFixed(b, offset + 8)
            and Wire.validEncodedFixed(b, offset + 16)
    elseif field.Required then
        return Wire.readHandle(b, offset) ~= 0
    end
    return true
end

local function isTail(field: Field): boolean
    return field.Kind == "repeated" or field.Kind == "map"
end

function Shape.validate(meta: Meta, b: buffer, offset: number, size: number): boolean
    if size < meta.MinWireSize or size > meta.MaxWireSize or size % 1 ~= 0 or
        offset < 0 or offset % 1 ~= 0 or offset > buffer.len(b) - size then
        return false
    end
    local cursor, stop = offset + meta.PrefixSize, offset + size
    for _, field in ipairs(meta.Fields) do
        if isTail(field) then
            local stride = field.Stride :: number
            if stop - cursor < 2 then return false end
            local count = buffer.readu16(b, cursor)
            cursor += 2
            if count > (field.Count :: number) or count > (stop - cursor) // stride then return false end
            local element = field.Element :: Field
            local keyField = field.Key
            local previous = 0
            for index = 1, count do
                local at = cursor
                if keyField then
                    local key = readers[keyField.Kind](b, at)
                    if index > 1 and key <= previous then return false end
                    previous = key
                    at += keyField.Width
                end
                if not validBytes(element, b, at) then return false end
                cursor += stride
            end
        elseif not validBytes(field, b, offset + field.Offset) then
            return false
        end
    end
    return cursor == stop
end

local function prepare(field: Field): any
    if field.Fields then
        return Shape.newPayload(field.Fields)
    elseif field.Branches then
        return { Tag = 0, Value = nil, _cache = {} }
    elseif isTail(field) then
        return { Count = 0, Values = {}, Keys = if field.Key then {} else nil, _cache = {} }
    elseif field.Element then
        local count = field.Count :: number
        local elements = table.create(count)
        for i = 1, count do elements[i] = prepare(field.Element) end
        return elements
    elseif field.Kind == "fvec3" then
        return { X = 0, Y = 0, Z = 0 }
    end
    return nil
end

function Shape.newPayload(fields: { Field }): Payload
    local result = {}
    for _, field in ipairs(fields) do result[field.Name] = prepare(field) end
    return result
end

local function readValue(field: Field, b: buffer, offset: number, dst: any): any
    if field.Fields then
        dst = dst or prepare(field)
        for _, member in ipairs(field.Fields) do
            dst[member.Name] = readValue(member, b, offset + member.Offset, dst[member.Name])
        end
    elseif field.Branches then
        dst = dst or prepare(field)
        local tag = buffer.readu8(b, offset)
        local value = readValue(field.Branches[tag], b, offset + 1, dst._cache[tag])
        dst._cache[tag] = value
        dst.Tag = tag
        dst.Value = value
    elseif field.Element then
        dst = dst or prepare(field)
        local stride = field.Stride :: number
        for i = 1, field.Count :: number do
            dst[i] = readValue(field.Element, b, offset + (i - 1) * stride, dst[i])
        end
    elseif field.Kind == "fvec3" then
        dst = dst or prepare(field)
        dst.X, dst.Y, dst.Z = Wire.readFixedVec3(b, offset)
    elseif field.Kind == "none" then
        return nil
    else
        return readers[field.Kind](b, offset)
    end
    return dst
end

local function clearTail(field: Field, dst: any, count: number)
    for i = count + 1, dst.Count do
        dst.Values[i] = nil
        if field.Key then dst.Keys[i] = nil end
    end
    dst.Count = count
end

function Shape.readValidated(meta: Meta, b: buffer, offset: number, dst: Payload)
    local cursor = offset + meta.PrefixSize
    for _, field in ipairs(meta.Fields) do
        local name = field.Name
        if isTail(field) then
            local stride = field.Stride :: number
            local element = field.Element :: Field
            local target = dst[name] or prepare(field)
            dst[name] = target
            local count = buffer.readu16(b, cursor)
            cursor += 2
            for i = 1, count do
                local at = cursor
                local key = field.Key
                if key then
                    target.Keys[i] = readers[key.Kind](b, at)
                    at += key.Width
                end
                local value = readValue(element, b, at, target._cache[i])
                if type(value) == "table" then target._cache[i] = value end
                target.Values[i] = value
                cursor += stride
            end
            clearTail(field, target, count)
        else
            dst[name] = readValue(field, b, offset + field.Offset, dst[name])
        end
    end
end

function Shape.open(meta: Meta, b: buffer, offset: number, size: number, dst: Payload): boolean
    if not Shape.validate(meta, b, offset, size) then return false end
    Shape.readValidated(meta, b, offset, dst)
    return true
end

-- Keep reusable references outside borrowed tables. Callbacks can replace,
-- freeze or install a metatable on any publicly reachable node.
type Storage = { [any]: any }

local function writable(value: any): any
    if not value or table.isfrozen(value) or getmetatable(value) ~= nil then return {} end
    table.clear(value)
    return value
end

local function copyValue(field: Field, dst: any, src: any, storage: Storage?, key: any): any
    local children: Storage? = nil
    if storage and type(src) == "table" then
        local slot = storage[key]
        if not slot then
            if isTail(field) then
                dst = prepare(field)
                slot = { value = dst, containers = { dst._cache, dst.Values, dst.Keys } }
            elseif field.Branches then
                dst = prepare(field)
                slot = { value = dst, cache = dst._cache }
            else
                dst = {}
                slot = { value = dst }
            end
            storage[key] = slot
        else
            dst = writable(slot.value)
            slot.value = dst
            if slot.cache then
                slot.cache = writable(slot.cache)
                dst._cache = slot.cache
            end
            local parts = slot.containers
            if parts then
                parts[1], parts[2] = writable(parts[1]), writable(parts[2])
                dst._cache, dst.Values, dst.Count = parts[1], parts[2], 0
                if parts[3] then
                    parts[3] = writable(parts[3])
                    dst.Keys = parts[3]
                end
            end
        end
        children = slot
    end
    if field.Fields then
        dst = dst or prepare(field)
        Shape.copy(field.Fields, dst, src, children)
    elseif field.Branches then
        dst = dst or prepare(field)
        local tag = src.Tag
        local value = copyValue(field.Branches[tag], dst._cache[tag], src.Value, children, tag)
        dst._cache[tag] = value
        dst.Tag, dst.Value = tag, value
    elseif field.Element then
        dst = dst or prepare(field)
        if isTail(field) then
            for i = 1, src.Count do
                if field.Key then dst.Keys[i] = src.Keys[i] end
                local value = copyValue(field.Element, dst._cache[i], src.Values[i], children, i)
                if type(value) == "table" then dst._cache[i] = value end
                dst.Values[i] = value
            end
            if children then
                -- Preserve empty cached element slots without exposing old payloads.
                for i = src.Count + 1, #children do
                    local child = children[i]
                    child.value = writable(child.value)
                    dst._cache[i] = child.value
                end
            end
            clearTail(field, dst, src.Count)
        else
            for i = 1, field.Count :: number do dst[i] = copyValue(field.Element, dst[i], src[i], children, i) end
        end
    elseif field.Kind == "fvec3" then
        dst = dst or prepare(field)
        dst.X, dst.Y, dst.Z = src.X, src.Y, src.Z
    else
        return src
    end
    return dst
end

function Shape.copy(fields: { Field }, dst: Payload, src: Payload, storage: Storage?)
    -- Numeric field positions keep cache keys distinct from the slot's private members.
    for index, field in ipairs(fields) do
        local name = field.Name
        dst[name] = copyValue(field, dst[name], src[name], storage, index)
    end
end

local function validValue(field: Field, value: any): boolean
    local kind = field.Kind
    if field.Fields then
        if type(value) ~= "table" then return false end
        for _, member in ipairs(field.Fields) do
            if not validValue(member, rawget(value, member.Name)) then return false end
        end
        return true
    elseif field.Branches then
        if type(value) ~= "table" then return false end
        local tag = rawget(value, "Tag")
        if type(tag) ~= "number" then return false end
        local branch = field.Branches[tag]
        return branch ~= nil and validValue(branch, rawget(value, "Value"))
    elseif field.Element then
        local count = field.Count :: number
        if not Wire.hasArrayLength(value, count) then return false end
        for i = 1, count do
            if not validValue(field.Element, rawget(value, i)) then return false end
        end
        return true
    elseif kind == "fvec3" then
        return type(value) == "table" and Wire.validFixed(rawget(value, "X")) and
            Wire.validFixed(rawget(value, "Y")) and Wire.validFixed(rawget(value, "Z"))
    elseif kind == "none" then
        return value == nil
    end
    return Wire.validScalar(kind, value, field.Required)
end

local function writeValue(field: Field, b: buffer, offset: number, value: any)
    if field.Fields then
        for _, member in ipairs(field.Fields) do
            writeValue(member, b, offset + member.Offset, rawget(value, member.Name))
        end
    elseif field.Branches then
        local tag = rawget(value, "Tag") :: number
        local branch = field.Branches[tag]
        buffer.writeu8(b, offset, tag)
        writeValue(branch, b, offset + 1, rawget(value, "Value"))
        local padding = field.Width - branch.Width - 1
        if padding > 0 then buffer.fill(b, offset + 1 + branch.Width, 0, padding) end
    elseif field.Element then
        local stride = field.Stride :: number
        for i = 1, field.Count :: number do
            writeValue(field.Element, b, offset + (i - 1) * stride, rawget(value, i))
        end
    elseif field.Kind == "fvec3" then
        Wire.writeFixedVec3(b, offset, rawget(value, "X") :: number, rawget(value, "Y") :: number,
            rawget(value, "Z") :: number)
    elseif field.Kind ~= "none" then
        writers[field.Kind](b, offset, value)
    end
end

function Shape.write(meta: Meta, writer: Wire.Writer, target: number, payload: Payload): boolean
    if type(payload) ~= "table" then return false end
    -- Read raw slots in both passes so user metamethods cannot change the measured input.
    local size = meta.MinWireSize
    for _, field in ipairs(meta.Fields) do
        local value = rawget(payload, field.Name)
        if isTail(field) then
            if type(value) ~= "table" then return false end
            local values, keys = rawget(value, "Values"), rawget(value, "Keys")
            local count = rawget(value, "Count")
            if type(count) ~= "number" or count < 0 or count > (field.Count :: number) or count % 1 ~= 0 then return false end
            local key = field.Key
            if type(values) ~= "table" or (key and type(keys) ~= "table") then return false end
            local previous = 0
            for i = 1, count do
                if key then
                    local entryKey = rawget(keys, i)
                    if not validValue(key, entryKey) or (i > 1 and entryKey <= previous) then return false end
                    previous = entryKey :: number
                end
                if not validValue(field.Element :: Field, rawget(values, i)) then return false end
            end
            size += count * (field.Stride :: number)
        elseif not validValue(field, value) then
            return false
        end
    end
    local b, offset = Wire.reserve(writer, meta.MessageId, size, target)
    if not b then return false end
    local cursor = offset + meta.PrefixSize
    for _, field in ipairs(meta.Fields) do
        local value = rawget(payload, field.Name)
        if isTail(field) then
            local stride = field.Stride :: number
            local container = value :: { [string]: any }
            local count = rawget(container, "Count") :: number
            local values = rawget(container, "Values") :: { [number]: any }
            local keys = rawget(container, "Keys") :: { [number]: any }
            buffer.writeu16(b, cursor, count)
            cursor += 2
            for i = 1, count do
                local at = cursor
                local key = field.Key
                if key then
                    writeValue(key, b, at, rawget(keys, i))
                    at += key.Width
                end
                writeValue(field.Element :: Field, b, at, rawget(values, i))
                cursor += stride
            end
        else
            writeValue(field, b, offset + field.Offset, value)
        end
    end
    Wire.commit(writer, size)
    return true
end

return table.freeze(Shape)

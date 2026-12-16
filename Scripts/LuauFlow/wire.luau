--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Host = require("@luauflow/host")

local Wire = {}
local U32 = 4294967296
local FIXED_LIMIT = 9007199254740992
local HANDLE_LIMIT = 281474976710655
local MAGIC = 0x4642464C
local VERSION = 1
local FRAME_SIZE = 32
local MESSAGE_SIZE = 12
local lower: { [string]: number } = { i8 = -128, i16 = -32768, i32 = -2147483648 }
local upper: { [string]: number } = {
    i8 = 127, i16 = 32767, i32 = 2147483647, u8 = 255, u16 = 65535, u32 = 4294967295, name = 4294967295,
}

export type Writer = {
    buf: buffer,
    cap: number,
    cursor: number,
    count: number,
    grow: Host.Grow?,
}

function Wire.newWriter(grow: Host.Grow?): Writer
    return { buf = buffer.create(0), cap = 0, cursor = FRAME_SIZE, count = 0, grow = grow }
end

local bindings = Host.bindings
Wire.out = Wire.newWriter(if bindings then bindings.native.growOutbound else nil)
Wire.deterministic = bindings ~= nil and bindings.det ~= nil
Wire.FrameSize = FRAME_SIZE
Wire.MessageSize = MESSAGE_SIZE

function Wire.readBool(b: buffer, o: number): boolean
    return buffer.readu8(b, o) ~= 0
end

function Wire.writeBool(b: buffer, o: number, value: boolean)
    buffer.writeu8(b, o, if value then 1 else 0)
end

function Wire.readHandle(b: buffer, o: number): number
    return buffer.readu32(b, o) + buffer.readu16(b, o + 4) * U32
end

function Wire.validHandle(id: any): boolean
    return type(id) == "number" and id >= 0 and id <= HANDLE_LIMIT and id == math.floor(id)
end

-- Internal writer for immutable scalar arguments checked before reserve.
function Wire.writeValidatedHandle(b: buffer, o: number, id: number)
    if id < U32 then
        buffer.writeu32(b, o, id)
        buffer.writeu32(b, o + 4, 0)
    else
        buffer.writeu32(b, o, id % U32)
        buffer.writeu32(b, o + 4, math.floor(id / U32))
    end
end

function Wire.writeHandle(b: buffer, o: number, id: number)
    assert(Wire.validHandle(id), "Invalid EntityId")
    Wire.writeValidatedHandle(b, o, id)
end

function Wire.validFixed(value: any): boolean
    return type(value) == "number" and value >= -FIXED_LIMIT and value <= FIXED_LIMIT and value % 1 == 0
end

function Wire.validScalar(kind: string, value: any, required: boolean?): boolean
    if kind == "fixed" then
        return Wire.validFixed(value)
    elseif kind == "handle" then
        return Wire.validHandle(value) and (not required or value ~= 0)
    elseif kind == "vec3" then
        return typeof(value) == "vector"
    elseif kind == "bool" then
        return type(value) == "boolean"
    elseif kind == "f32" or kind == "f64" then
        return type(value) == "number"
    end
    return type(value) == "number" and value >= (lower[kind] or 0) and value <= upper[kind] and value % 1 == 0
end

function Wire.hasArrayLength(values: any, count: number): boolean
    return type(values) == "table" and rawlen(values) == count
end

function Wire.validArray(values: any, count: number, kind: string, required: boolean?): boolean
    if not Wire.hasArrayLength(values, count) then return false end
    for i = 1, count do
        if not Wire.validScalar(kind, rawget(values, i), required) then return false end
    end
    return true
end

function Wire.validEncodedFixed(b: buffer, o: number): boolean
    local hi = buffer.readi32(b, o + 4)
    return (hi >= -0x00200000 and hi < 0x00200000) or
        (hi == 0x00200000 and buffer.readu32(b, o) == 0)
end

function Wire.readFixed(b: buffer, o: number): number
    local lo = buffer.readu32(b, o)
    local hi = buffer.readi32(b, o + 4)
    assert((hi >= -0x00200000 and hi < 0x00200000) or (hi == 0x00200000 and lo == 0), "Fixed value out of range")
    return hi * U32 + lo
end

function Wire.writeFixed(b: buffer, o: number, value: number)
    assert(value >= -FIXED_LIMIT and value <= FIXED_LIMIT and value == math.floor(value), "Invalid fixed value")
    if value == 0 then
        value = 0
    end
    buffer.writeu32(b, o, value % U32)
    buffer.writei32(b, o + 4, math.floor(value / U32))
end

function Wire.readVec3(b: buffer, o: number): vector
    return vector.create(buffer.readf32(b, o), buffer.readf32(b, o + 4), buffer.readf32(b, o + 8))
end

function Wire.writeVec3(b: buffer, o: number, value: vector)
    buffer.writef32(b, o, value.x)
    buffer.writef32(b, o + 4, value.y)
    buffer.writef32(b, o + 8, value.z)
end

function Wire.readFixedVec3(b: buffer, o: number): (number, number, number)
    return Wire.readFixed(b, o), Wire.readFixed(b, o + 8), Wire.readFixed(b, o + 16)
end

function Wire.writeFixedVec3(b: buffer, o: number, x: number, y: number, z: number)
    Wire.writeFixed(b, o, x)
    Wire.writeFixed(b, o + 8, y)
    Wire.writeFixed(b, o + 16, z)
end

function Wire.bind(w: Writer, b: buffer, lo: number, hi: number, frame: number, flags: number)
    local cap = buffer.len(b)
    assert(cap >= FRAME_SIZE, "Frame buffer is too small")
    w.buf, w.cap, w.cursor, w.count = b, cap, FRAME_SIZE, 0
    buffer.writeu32(b, 0, MAGIC)
    buffer.writeu16(b, 4, VERSION)
    buffer.writeu16(b, 6, flags)
    buffer.writeu32(b, 8, lo)
    buffer.writeu32(b, 12, hi)
    buffer.writeu32(b, 16, frame)
    buffer.writeu32(b, 28, 0)
end

function Wire.bindOutbound(b: buffer, lo: number, hi: number, frame: number)
    Wire.bind(Wire.out, b, lo, hi, frame, 1)
end

function Wire.reserve(w: Writer, msgId: number, payloadSize: number, target: number): (buffer?, number)
    if type(payloadSize) ~= "number" or payloadSize < 0 or payloadSize > 65535 or payloadSize % 1 ~= 0
        or not Wire.validHandle(target) then
        return nil, 0
    end
    local cursor = w.cursor
    local offset = cursor + MESSAGE_SIZE
    local required = offset + payloadSize
    if required > w.cap then
        local grow = w.grow
        if not grow then
            return nil, 0
        end
        local grown, cap = grow(cursor, required)
        if not grown then
            return nil, 0
        end
        assert(cap == buffer.len(grown) and cap >= required, "Invalid grown buffer")
        w.buf, w.cap = grown, cap
    end
    local b = w.buf
    buffer.writeu16(b, cursor, msgId)
    buffer.writeu16(b, cursor + 2, payloadSize)
    Wire.writeValidatedHandle(b, cursor + 4, target)
    return b, offset
end

function Wire.commit(w: Writer, payloadSize: number)
    w.cursor += MESSAGE_SIZE + payloadSize
    w.count += 1
end

function Wire.finish(w: Writer): (number, number)
    buffer.writeu32(w.buf, 20, w.count)
    buffer.writeu32(w.buf, 24, w.cursor - FRAME_SIZE)
    return w.cursor, w.count
end

function Wire.finishOutbound(): (number, number)
    return Wire.finish(Wire.out)
end

function Wire.readFrame(b: buffer, direction: number, totalBytes: number?): (number, number, number, number, number)
    local cap = buffer.len(b)
    assert(cap >= FRAME_SIZE, "Truncated frame header")
    local stop = FRAME_SIZE + buffer.readu32(b, 24)
    assert(stop <= cap and (totalBytes == nil or totalBytes == stop), "Invalid frame length")
    assert(buffer.readu32(b, 0) == MAGIC and buffer.readu16(b, 4) == VERSION, "Invalid frame format")
    assert(bit32.band(buffer.readu16(b, 6), 1) == direction and buffer.readu32(b, 28) == 0, "Invalid frame direction or reserved bits")
    local count = buffer.readu32(b, 20)
    assert(count <= (stop - FRAME_SIZE) // MESSAGE_SIZE, "Invalid message count")
    return count, stop, buffer.readu32(b, 8), buffer.readu32(b, 12), buffer.readu32(b, 16)
end

function Wire.readMessage(b: buffer, cursor: number, stop: number): (number, number, number, number, number)
    local remaining = stop - cursor
    assert(remaining >= MESSAGE_SIZE, "Truncated message header")
    local size = buffer.readu16(b, cursor + 2)
    assert(remaining - MESSAGE_SIZE >= size, "Truncated message payload")
    return buffer.readu16(b, cursor), size, Wire.readHandle(b, cursor + 4), buffer.readu8(b, cursor + 11), cursor + MESSAGE_SIZE
end

return Wire

--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Schema = require("@luauflow/schema")
local Wire = require("@luauflow/wire")

local Debug = { ghostEventsDropped = 0 }
local settings = { DEBUG = false }

function Debug.bind(facade: { DEBUG: boolean })
    settings = facade
end

function Debug.isEnabled(): boolean
    return settings.DEBUG
end

local function markDebug()
    local b = Wire.out.buf
    buffer.writeu16(b, 6, bit32.bor(buffer.readu16(b, 6), 4))
end

function Debug.stateChanged(target: number, from: number, to: number, event: number): boolean
    if settings.DEBUG and Schema.core().write_DebugStateChanged(Wire.out, target, from, to, event) then
        markDebug()
        return true
    end
    return false
end

function Debug.log(target: number, level: number, text: number, value: number?): boolean
    if settings.DEBUG and Schema.core().write_DebugLog(Wire.out, target, level, text, value or 0) then
        markDebug()
        return true
    end
    return false
end

local function formatTrace(message: any, thread: thread?): string
    local kind = type(message)
    if kind ~= "string" and kind ~= "number" and kind ~= "boolean" and kind ~= "nil" then
        -- Error objects can have failing user metamethods or VM-local addresses.
        message = kind
    end
    if thread then
        return debug.traceback(thread, tostring(message), 0)
    end
    return debug.traceback(tostring(message), 3)
end

function Debug.traceback(message: any, thread: thread?): string
    local ok, trace = pcall(formatTrace, message, thread)
    return if ok then trace else "Entity failed (traceback unavailable)"
end

function Debug.assert(condition: any, message: string?): any
    return assert(condition, message)
end

-- The analyzer infers one pcall result for a callback with no return values.
-- The VM still supplies the error object as the second result on failure.
Debug.protect = (pcall :: any) :: <T...>((T...) -> (), T...) -> (boolean, any)

return Debug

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

function Debug.traceback(message: any, thread: thread?): string
    if thread then
        return debug.traceback(thread, tostring(message), 0)
    end
    return debug.traceback(tostring(message), 2)
end

function Debug.assert(condition: any, message: string?): any
    return assert(condition, message)
end

-- The analyzer infers one pcall result for a callback with no return values.
-- The VM still supplies the error object as the second result on failure.
Debug.protect = (pcall :: any) :: <T...>((T...) -> (), T...) -> (boolean, any)

return Debug

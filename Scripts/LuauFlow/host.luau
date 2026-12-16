--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.

export type Grow = (number, number) -> (buffer?, number)
export type Resolve = (number) -> (any, number)
export type Deterministic = {
    fx_add: (number, number) -> number,
    fx_sub: (number, number) -> number,
    fx_mul: (number, number) -> number,
    fx_div: (number, number) -> number,
    fx_sqrt: (number) -> number,
    fx_sin: (number) -> number,
    fx_cos: (number) -> number,
    fx_atan2: (number, number) -> number,
    -- rand yields an unsigned 32-bit integer. randRange includes both endpoints.
    -- Pass a live entity's id or opaque handle to select its independent stream.
    rand: (entityHandle: any?) -> number,
    randRange: (first: number, last: number, entityHandle: any?) -> number,
    frame: () -> number,
    dt: () -> number, -- Integer milliseconds.
}
export type Bindings = {
    native: {
        driverVersion: number?,
        growOutbound: Grow,
        preflightInbound: ((buffer) -> boolean?)?,
        resetFlatPayload: (({ [any]: any }, number) -> { [any]: any })?,
        bindMappingDriver: ((any) -> (any, any))?,
        bindBatchDriver: ((any, any) -> any)?,
        internName: (string) -> number,
        moduleScope: () -> (string?, boolean),
        isDenseArray: ((any) -> boolean)?,
        resolveHandleInfo: Resolve,
    },
    query: { [string]: (...any) -> ...any },
    det: Deterministic?,
    enabledModules: { string },
    actionId: ((number) -> number)?,
    DEBUG: boolean?,
}

-- Runtime injects a readonly LF into the module environment. Keep the public
-- script facade separate from that table and capture the bindings at load time.
local injected = _G.LF
local bindings: Bindings? = injected :: any
-- The exported definitions supply _G.LF.query's exact type. Standalone Luau
-- uses the built-in dynamic _G type, and the facade still has an empty query table.
local query = (if injected then injected.query else {}) :: typeof(injected.query)
local function moduleScope(): (string?, boolean)
    if bindings and bindings.native.moduleScope then
        return bindings.native.moduleScope()
    end
    return nil, false
end

return { bindings = bindings, query = query, moduleScope = moduleScope }

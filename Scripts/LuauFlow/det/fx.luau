--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Host = require("@luauflow/host")

local bindings = assert(Host.bindings, "Fixed arithmetic requires a LuauFlow runtime")
local det = assert(bindings.det, "Fixed arithmetic requires deterministic execution")

-- Values are raw fixed integers. Angles are quantized radians with a full turn of 2 * PI.
return table.freeze({
    SCALE = 10000,
    PI = 31416,
    add = det.fx_add,
    sub = det.fx_sub,
    mul = det.fx_mul,
    div = det.fx_div,
    sqrt = det.fx_sqrt,
    sin = det.fx_sin,
    cos = det.fx_cos,
    atan2 = det.fx_atan2,
})

-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Presentation = require("@luauflow/presentation")
local Wire = require("@luauflow/wire")
local Step = require("@luauflow/step")

local marker = LF.name("GrowthMarker")
local contexts = {}
local function enter(ctx)
    local index = ctx.spawnFlags
    contexts[index] = ctx
    Presentation.setStance(ctx, index)
    assert(Wire.out.cap == (if index == 1 then 32 else 64))
    assert(LF.emitSignal(ctx, marker, index))
    assert(Wire.out.cap == (if index == 1 then 64 else 128))
    if index == 2 then
        assert(LF.emitSignal(ctx, marker, 3))
    end
end

HFSM.register(LF.name("Growth"), HFSM.define({
    name = "Growth", initial = "Active", stateNames = { "Active" },
    states = { Active = { enter = enter } },
}))

Step.onPostStep(function()
    for _, ctx in ipairs(contexts) do
        assert(not ctx._faulted, ctx._error)
        assert(ctx._syncedSentEpoch == (if LF.frame() == 1 then 0 else 1))
    end
end)

local boot = require("@luauflow/boot")
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Step = require("@luauflow/step")
local success = false
local function enter(ctx)
    local ok = pcall(LF.query.sample, ctx.id, 12.5, true, vector.create(1, 2, 3))
    assert(not ok)
    assert(LF.query.sample(ctx.id, 12.5, true, vector.create(1, 2, 3)) == nil)
    success = true
end
Step.onPostStep(function() assert(success) end)
HFSM.register(LF.name("Agent"), HFSM.define({
    name = "Agent", initial = "Active", stateNames = { "Active" },
    states = { Active = { enter = enter } },
}))
return boot

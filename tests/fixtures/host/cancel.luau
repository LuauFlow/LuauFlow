local boot = require("@luauflow/boot")
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Step = require("@luauflow/step")
local Core = require("@luauflow-gen/Core.buffer.gen")
local RT = require("@luauflow-gen/CoreRealtime.buffer.gen")
local Wire = require("@luauflow/wire")
local subject
HFSM.register(LF.name("Agent"), HFSM.define({
    name = "Agent", initial = "Active", stateNames = { "Active" },
    states = { Active = { enter = function(ctx) subject = ctx.id end } },
}))
Step.onPostStep(function()
    if LF.frame() == 1 then
        assert(RT.write_MoveToEntity(Wire.out, subject, 1, subject, 0, 1))
    elseif LF.frame() == 2 then
        assert(Core.write_CancelAction(Wire.out, subject, 1))
        assert(RT.write_MoveTo(Wire.out, subject, 2, vector.create(1,2,3), 0, 1))
        assert(Core.write_CancelAction(Wire.out, subject, 1))
    end
end)
return boot

local boot = require("@luauflow/boot")
local LF = require("@luauflow/core")
local Core = require("@luauflow-gen/Core.buffer.gen")
local RT = require("@luauflow-gen/CoreRealtime.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local Step = require("@luauflow/step")
local Scheduler = require("@luauflow/scheduler")
local Wire = require("@luauflow/wire")
local function emit(ctx, token)
    return RT.write_MoveToEntity(Wire.out, ctx.id, token, ctx.id, 1, 2)
end
local function run(ctx)
    local result = Scheduler.runAction(ctx, emit, nil)
    assert(LF.requestDespawn(ctx, result + 1))
end
HFSM.register(LF.name("Agent"), HFSM.define({
    name = "Agent", initial = "Active", stateNames = { "Active" },
    states = { Active = { run = run } },
}))
return boot

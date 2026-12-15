-- Shared by the C++ oracle, .NET and Unity. One result signal per completed action.
local boot = require("@luauflow/boot")
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Step = require("@luauflow/step")
local Scheduler = require("@luauflow/scheduler")
local Wire = require("@luauflow/wire")
local Core = require("@luauflow-gen/Core.buffer.gen")
local Move = require("@luauflow-gen/CoreDeterminism.buffer.gen")
local Presentation = require("@luauflow-gen/CorePresentation.buffer.gen")
local det = assert(LF.det)
local wave = LF.name("Wave")
local missing = LF.name("Missing")
local doneSignal = LF.name("Completed")
local anchor, runner, stage, ready, stopAt = 0, nil, 0, 1, 0
local function emit(ctx, token)
    if stage == 1 then
        return Move.write_MoveToFixed(Wire.out, ctx.id, token, det.randRange(12000, 17000, ctx.id), -3000, 120, 0, 4)
    elseif stage == 2 then
        return Move.write_MoveToEntityFixed(Wire.out, ctx.id, token, anchor, 0, 6)
    elseif stage == 3 or stage == 5 then
        return Presentation.write_PlayAction(Wire.out, ctx.id, token, if stage == 3 then wave else missing, 1000)
    end
    stopAt = det.frame() + 1
    return Move.write_MoveToFixed(Wire.out, ctx.id, token, 9300000, 0, 0, 0, 2)
end
local function done(ctx, result)
    local expected = if stage == 4 then Core.ActionResult.Cancelled elseif stage == 5 or (stage == 2 and ctx.spawnFlags == 2) then Core.ActionResult.Failed else Core.ActionResult.Succeeded
    assert(result == expected, "unexpected simulation result")
    assert(Core.write_EmitSignal(Wire.out, ctx.id, doneSignal, stage * 10 + result, 0))
    ready = det.frame() + 1
end
local function enter(ctx)
    if ctx.spawnFlags == 1 then anchor = ctx.id else runner = ctx end
end
HFSM.register(LF.name("Agent"), HFSM.define({
    name = "Agent", initial = "Active", stateNames = { "Active" },
    states = { Active = { enter = enter } },
}))
Step.onPostStep(function()
    assert(runner and not runner._faulted and anchor ~= 0, "invalid simulation participant")
    local frame = det.frame()
    if frame == stopAt then assert(Move.write_StopMoveFixed(Wire.out, runner.id)) end
    if frame == ready then
        stage = stage % 5 + 1
        assert(Scheduler.startAction(runner, emit, nil, done))
    end
end)
return boot

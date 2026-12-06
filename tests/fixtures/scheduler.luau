-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")

assert(boot.modules.Core and not boot.modules.CorePresentation and not LF.actionId)
local skill = LF.name("CustomSkill")
local finish = LF.name("FinishSkill")
local current
local heapAtWarmup

local function emit(ctx, token, enabled)
    return enabled and LF.emitSignal(ctx, skill, token)
end

local function run(ctx)
    current = ctx
    local slot = ctx._pendingAction
    while true do
        local rejected, unusedToken = Scheduler.runAction(ctx, emit, nil, false)
        assert(rejected == Core.ActionResult.Failed and unusedToken == 0 and not slot.active)
        local result, token = Scheduler.runAction(ctx, emit, nil, true)
        assert(result == Core.ActionResult.Failed or result == Core.ActionResult.Cancelled)
        assert(token > 0 and not slot.active and ctx._pendingAction == slot)
    end
end

local function onSignal(ctx, payload)
    assert(payload.Name == finish)
    if payload.Param == Core.ActionResult.Interrupted then
        return "Stopped"
    end
    -- Core-only has no async intent. The custom skill transport acknowledges
    -- its EmitSignal through the scheduler's normal token/epoch filter.
    assert(Scheduler.actionDone(ctx, ctx._pendingAction.token, ctx.hostEpoch, payload.Param))
end

HFSM.register(LF.name("SchedulerOnly"), HFSM.define({
    name = "SchedulerOnly", initial = "Active", stateNames = { "Active", "Stopped" },
    states = {
        Active = { run = run, on = { Signal = onSignal }, eventNames = { "Signal" } },
        Stopped = {},
    },
}))

Step.onPostStep(function()
    assert(not current._faulted, current._error)
    if LF.frame() == 101 then
        heapAtWarmup = gcinfo()
    elseif LF.frame() == 701 then
        assert(gcinfo() == heapAtWarmup, "Scheduler hot path grew the Luau heap")
    elseif LF.frame() >= 702 then
        assert(not current._pendingAction.active and current._co == nil)
    end
end)

-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")
local Timer = require("@luauflow/timer")

local actionName = LF.name("PoolAction")
local previous, previousAction, previousWait
local cleanupChecks = 0

local function emit(ctx, token)
    return LF.emitSignal(ctx, actionName, token)
end

local function unexpected()
    error("A despawned entity emitted an action, received a completion, or woke a timer")
end

local function expectWorkRejected(ctx)
    assert(not Scheduler.startAction(ctx, unexpected, unexpected, unexpected))
    local result, token = Scheduler.runAction(ctx, unexpected, unexpected)
    assert(result == Core.ActionResult.Failed and token == 0)
    assert(Scheduler.waitEvent(ctx, actionName, 0) == nil)
    Scheduler.wait(ctx, 0)
    Scheduler.waitFrames(ctx, 1)
    assert(ctx._wait.kind == nil and ctx._wait.timerId == nil)
end

local function enter(ctx)
    if ctx.spawnFlags == 1 then
        previous = ctx
    else
        assert(ctx == previous and not ctx._despawning and not ctx._dead)
        assert(ctx._pendingAction == previousAction and ctx._wait == previousWait)
        assert(cleanupChecks == 2 and ctx._co == nil and ctx._nextToken == 0)
        assert(ctx._resumeKind == nil and ctx._resumeValue == nil and ctx._pendingReemitEpoch == 0)
        assert(next(ctx._waitPayload) == nil and next(ctx._waitPayloadChildren) == nil)
    end
    assert(Scheduler.startAction(ctx, emit, emit, unexpected, ctx, ctx, ctx, ctx))
end

local function exit(ctx)
    expectWorkRejected(ctx)
    cleanupChecks += 1
end

local function onDespawn(ctx)
    expectWorkRejected(ctx)
    cleanupChecks += 1
    previousAction, previousWait = ctx._pendingAction, ctx._wait
    -- Exercise release independently of the scheduler guard and its earlier interrupt.
    previousAction.active, previousAction.token, previousAction.hostEpoch = true, 71, 9
    previousAction.reemit, previousAction.onDone = unexpected, unexpected
    previousAction.continuedMinEpoch, previousAction.reemitEpoch, previousAction.completedToken = 8, 10, 70
    previousAction[1], previousAction[2], previousAction[3], previousAction[4] = ctx, ctx, ctx, ctx
    previousWait.kind, previousWait.eventName = "Event", actionName
    previousWait.token, previousWait.hostEpoch, previousWait.continuedMinEpoch = 71, 9, 8
    previousWait.timerId = Timer.schedule(0, false, unexpected, ctx)
    ctx._waitPayload.Other, ctx._waitPayloadChildren.Other = ctx, ctx
    ctx._resumeKind, ctx._resumeValue = unexpected, ctx
end

HFSM.register(LF.name("PoolAction"), HFSM.define({
    name = "PoolAction", initial = "Active",
    states = { Active = { enter = enter, exit = exit } },
    onDespawn = onDespawn,
}))

Step.onPostStep(function()
    if LF.frame() == 2 then
        assert(cleanupChecks == 2 and previous._dead)
        local action, wait = previousAction, previousWait
        assert(not action.active and action.token == 0 and action.hostEpoch == 0)
        assert(action.continuedMinEpoch == nil and action.reemitEpoch == nil and action.completedToken == nil)
        assert(action.reemit == nil and action.onDone == nil and next(previous._waitPayload) == nil)
        assert(action[1] == nil and action[2] == nil and action[3] == nil and action[4] == nil)
        assert(wait.token == 0 and wait.hostEpoch == 0 and wait.continuedMinEpoch == 0 and wait.eventName == nil)
        expectWorkRejected(previous)
    end
end)

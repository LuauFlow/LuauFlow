-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")

local signal = LF.name("PrivatePayload")
local contexts = {}

local function emit()
    return true
end

local function run(ctx)
    contexts[ctx.spawnFlags] = ctx
    local result = Scheduler.runAction(ctx, emit, nil)
    assert(result == Core.ActionResult.Succeeded)
    for _ = 1, 2 do
        local payload = Scheduler.waitEvent(ctx, signal)
        assert(payload == ctx._waitWirePayloads[Core.Id.Signal] and payload.Param == 111 * ctx.spawnFlags)
        assert(LF.emitSignal(ctx, signal, payload.Param))
    end
end

HFSM.register(LF.name("Waiters"), HFSM.define({
    name = "Waiters", initial = "Waiting", stateNames = { "Waiting" },
    states = { Waiting = { run = run } },
}))

Step.onPostStep(function()
    local frame = LF.frame()
    if frame == 1 then
        assert(contexts[1]._waitPayload ~= contexts[2]._waitPayload)
        for _, ctx in ipairs(contexts) do
            local token = ctx._pendingAction.token
            assert(not Scheduler.actionDone(ctx, token + 1, ctx.hostEpoch, Core.ActionResult.Failed))
            assert(not Scheduler.actionDone(ctx, token, ctx.hostEpoch + 1, Core.ActionResult.Failed))
            assert(ctx._pendingAction.active and ctx._wait.token == token)
            assert(Scheduler.actionDone(ctx, token, ctx.hostEpoch, Core.ActionResult.Succeeded))
        end
    end
    assert(not contexts[2]._faulted, contexts[2]._error)
    if frame < 4 then
        assert(not contexts[1]._faulted, contexts[1]._error)
        assert(Scheduler.idleCount() == 0)
    else
        assert(contexts[1]._co == nil and contexts[2]._co == nil)
        assert(Scheduler.idleCount() == 1)
    end
end)

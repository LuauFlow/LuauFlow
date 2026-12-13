-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
local Realtime = if boot.modules.CoreRealtime then require("@luauflow-gen/CoreRealtime.buffer.gen") else nil
local Presentation = if boot.modules.CorePresentation then require("@luauflow-gen/CorePresentation.buffer.gen") else nil

local action = LF.name("AcceptanceAction")
local goalEvent = LF.name("SupplyGoal")
local contexts = {}

local function emit(ctx, token, goal)
    if Realtime then
        return Realtime.write_MoveToEntity(Wire.out, ctx.id, token, goal, 5, 2)
    end
    return Presentation.write_PlayAction(Wire.out, ctx.id, token, action, 1000)
end

local function run(ctx)
    local goal = ctx.id
    if ctx.spawnFlags == 2 then
        Scheduler.waitFrames(ctx, 1)
    elseif ctx.spawnFlags == 3 then
        goal = Scheduler.waitEvent(ctx, goalEvent).Other
    end
    local reemit = if ctx.spawnFlags == 5 then nil else emit
    local result, token = Scheduler.runAction(ctx, emit, reemit, goal)
    assert(token ~= 0, "Action was not issued")
    assert(LF.requestDespawn(ctx, result))
end

local replacement
local function enter(ctx)
    table.insert(contexts, ctx)
    if ctx.spawnFlags == 4 then
        replacement = ctx
    end
end

local function despawn(ctx)
    for i, active in ipairs(contexts) do
        if active == ctx then
            table.remove(contexts, i)
            break
        end
    end
end

HFSM.register(LF.name("OneAction"), HFSM.define({
    name = "OneAction", initial = "Active", stateNames = { "Active", "Replacement" },
    states = {
        Active = { enter = enter, run = run },
        Replacement = { run = run },
    },
    onDespawn = despawn,
}))
HFSM.register(LF.name("Passive"), HFSM.define({
    name = "Passive", initial = "Active", stateNames = { "Active" },
    states = { Active = { enter = enter } },
    onDespawn = despawn,
}))

Step.onPostStep(function()
    if LF.frame() == 2 and replacement then
        HFSM.transition(replacement, "Replacement")
    end
    for _, ctx in ipairs(contexts) do
        assert(not ctx._faulted, ctx._error)
    end
end)

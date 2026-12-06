-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Presentation = require("@luauflow-gen/CorePresentation.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")

local action = LF.name("OverflowAction")
local first, migrating
local function fill(ctx)
    assert(LF.requestDespawn(ctx, 3))
    assert(Wire.out.cursor == 45)
end

local function emit(ctx, token)
    return Presentation.write_PlayAction(Wire.out, ctx.id, token, action, 1000)
end

local function run(ctx)
    local initialReject = ctx.spawnFlags == 1
    if initialReject then
        first = ctx
        fill(ctx)
    else
        migrating = ctx
    end
    local result, token = Scheduler.runAction(ctx, emit, emit)
    assert(result == Core.ActionResult.Failed)
    assert(token == (if initialReject then 0 else 1))
    assert(not ctx._pendingAction.active and ctx._wait.kind == nil)
    ctx.bb.finished = true
end

HFSM.register(LF.name("Overflow"), HFSM.define({
    name = "Overflow", initial = "Active", stateNames = { "Active" },
    states = { Active = { run = run, on = { HostMigrated = fill }, eventNames = { "HostMigrated" } } },
}))

Step.onPostStep(function()
    local frame = LF.frame()
    if frame == 1 then
        assert(not first._faulted and first.bb.finished)
    elseif frame == 2 then
        assert(not migrating._faulted and migrating._pendingAction.active)
    elseif frame >= 4 then
        assert(not migrating._faulted and migrating.bb.finished)
    end
end)

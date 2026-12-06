--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Clock = require("@luauflow/clock")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local Host = require("@luauflow/host")
local Inbound = require("@luauflow/inbound")
local Scheduler = require("@luauflow/scheduler")
local Schema = require("@luauflow/schema")
local Timer = require("@luauflow/timer")
local Wire = require("@luauflow/wire")

local Step = {}
local registry: Schema.Registry? = nil
type Hook = () -> ()
type HookSlot = { modulePath: string, index: number, callback: Hook }
type PostStep = { byModule: { [string]: { Hook } }, ordered: { HookSlot } }
type Reload = {
    candidatePostStep: PostStep,
    preparedPostStep: PostStep?,
    protocols: { Schema.Protocol }?,
}
local postStep: PostStep = { byModule = {}, ordered = {} }
local reload: Reload? = nil

function Step.configure(schema: Schema.Registry, resolve: Host.Resolve?)
    Inbound.configure(schema, resolve)
    registry = schema
    Schema.activate(schema)
    Clock.now, Clock.frame, Clock.dt, Clock.stepCount = 0, 0, 0, 0
end

local function addPostHook(target: PostStep, modulePath: string, hook: Hook)
    local hooks = target.byModule[modulePath]
    if not hooks then
        hooks = {}
        target.byModule[modulePath] = hooks
    end
    table.insert(hooks, hook)
    table.insert(target.ordered, { modulePath = modulePath, index = #hooks, callback = hook })
end

function Step.onPostStep(hook: Hook)
    local modulePath, candidate = Host.moduleScope()
    local target = if candidate then assert(reload).candidatePostStep else postStep
    addPostHook(target, modulePath or "", hook)
end

Step.onPostStep(Entity.flushTerminals)
Step.queueTerminal = Entity.queueTerminal

function Step.flushPostHooks()
    for _, slot in ipairs(postStep.ordered) do
        slot.callback()
    end
end

function Step.beginReload()
    reload = { candidatePostStep = { byModule = {}, ordered = {} } }
    HFSM.beginReload()
    Inbound.beginReload()
end

function Step.prepareReload(reloaded: { [string]: boolean }, replacements: { [Entity.Machine]: Entity.Machine }, protocols: { Schema.Protocol }): number
    local transaction = assert(reload)
    local candidate = transaction.candidatePostStep
    local prepared: PostStep = { byModule = {}, ordered = {} }
    -- Reuse existing slots in registration order and append additional hooks.
    for _, slot in ipairs(postStep.ordered) do
        local path = slot.modulePath
        local callback: Hook? = slot.callback
        if reloaded[path] then
            local hooks = candidate.byModule[path]
            callback = hooks and hooks[slot.index]
        end
        if callback then
            addPostHook(prepared, path, callback)
        end
    end
    for _, slot in ipairs(candidate.ordered) do
        local path = slot.modulePath
        local previous = postStep.byModule[path]
        if reloaded[path] and (not previous or slot.index > #previous) then
            addPostHook(prepared, path, slot.callback)
        end
    end
    local bindings = if #protocols > 0 then Schema.prepareReload(protocols) else nil
    Inbound.prepareReload(reloaded, registry, bindings)
    transaction.preparedPostStep, transaction.protocols = prepared, protocols
    return HFSM.prepareReload(reloaded, replacements)
end

function Step.commitReload()
    local transaction = assert(reload)
    local prepared, protocols = assert(transaction.preparedPostStep), assert(transaction.protocols)
    HFSM.commitReload()
    Schema.commitReload(protocols)
    Inbound.commitReload()
    postStep, reload = prepared, nil
end

function Step.abortReload()
    reload = nil
    HFSM.abortReload()
    Inbound.abortReload()
end

function Step.stepOnce(inbound: buffer, outbound: buffer, dt: number, frame: number): (number, number)
    local schema = registry
    assert(schema, "Step is not configured")
    Wire.bindOutbound(outbound, schema.lo, schema.hi, frame)
    local count, stop = Schema.assertFrame(inbound, frame)
    Clock.advance(dt, frame)
    Scheduler.flushPendingCancels()
    HFSM.applyReload()
    Inbound.dispatchAll(inbound, count, stop)
    Timer.fire(Clock.now, Clock.stepCount)
    Scheduler.flushResumes()
    HFSM.flushPendingTransitions()
    Step.flushPostHooks()
    return Wire.finishOutbound()
end

function Step.stepLoop()
    local inbound, outbound, dt, frame = coroutine.yield()
    while true do
        local bytes, count = Step.stepOnce(inbound, outbound, dt, frame)
        inbound, outbound, dt, frame = coroutine.yield(bytes, count)
    end
end

return Step

--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Clock = require("@luauflow/clock")
local Debug = require("@luauflow/debug")
local Entity = require("@luauflow/entity")
local Ordered = require("@luauflow/ordered")
local Schema = require("@luauflow/schema")
local Timer = require("@luauflow/timer")
local Wire = require("@luauflow/wire")
local Shape = require("@luauflow/wire_shape")

local Scheduler = {}
type Context = Entity.EntityContext
export type EmitFn = Entity.EmitFn
export type WaitSlot = Entity.WaitSlot
export type PendingActionSlot = Entity.PendingActionSlot

local POOL_IDLE = {}
local POOL_IDLE_RESULT = {}
local WAITING = {}
local NO_RESUME_VALUE = {}
local idle: { thread } = {}
local resumes: { number } = {}
local reemits: { number } = {}
local cancelIds: { number } = {}
local cancelTokens: { number } = {}
local onResult: (Context, string) -> ()
local onFault: (Context, any) -> ()

function Scheduler.connect(result: (Context, string) -> (), fault: (Context, any) -> ())
    onResult, onFault = result, fault
end

local function trampoline()
    while true do
        local run, ctx = coroutine.yield(POOL_IDLE)
        local nextState = run(ctx)
        coroutine.yield(POOL_IDLE_RESULT, nextState)
    end
end

local function acquire(): thread
    if #idle > 0 then
        return table.remove(idle) :: thread
    end
    local co = coroutine.create(trampoline)
    local ok, marker = coroutine.resume(co)
    assert(ok and marker == POOL_IDLE, "Invalid coroutine prewarm")
    return co
end

function Scheduler.idleCount(): number
    return #idle
end

local function enqueue(ctx: Context, kind: string | Entity.ActionDoneFn, value: any)
    if not ctx._resumeKind then
        table.insert(resumes, ctx.id)
    end
    ctx._resumeKind, ctx._resumeValue = kind, if value == nil then NO_RESUME_VALUE else value
end

local function clearWait(ctx: Context)
    local wait = rawget(ctx, "_wait") :: WaitSlot?
    if not wait then
        return
    end
    local timer = wait.timer
    wait.state, wait.timer, wait.event = false, false, false
    if type(timer) == "table" then
        Timer.cancel(timer)
    end
    wait.token, wait.hostEpoch, wait.continuedMinEpoch = 0, 0, 0
end

local function wake(ctx: Context, value: any)
    clearWait(ctx)
    enqueue(ctx, "Wake", value)
end

local function complete(ctx: Context, result: number)
    local action = ctx._pendingAction
    local onDone = action.onDone
    action.completedToken = action.token
    Entity.clearAction(action)
    if onDone then
        enqueue(ctx, onDone, result)
    else
        wake(ctx, result)
    end
end

local function canSchedule(ctx: Context): boolean
    return not rawget(ctx, "_despawning") and not rawget(ctx, "_dead")
end

Scheduler.canSchedule = canSchedule

function Scheduler.start(ctx: Context, run: (Context) -> string?)
    if canSchedule(ctx) then
        enqueue(ctx, "Start", run)
    end
end

function Scheduler.nextToken(ctx: Context): number
    local token = ctx._nextToken % 4294967295 + 1
    ctx._nextToken = token
    return token
end

local function checkWait(ctx: Context)
    assert(ctx._co and coroutine.running() == ctx._co and not ctx._wait.state, "Wait must run in the active state coroutine")
end

local function beginAction(ctx: Context, emit: EmitFn, reemit: EmitFn?, onDone: Entity.ActionDoneFn?,
    a1: any, a2: any, a3: any, a4: any): number
    local pending = rawget(ctx, "_pendingAction")
    assert(not pending or not pending.active, "Entity already has a pending action")
    local token = Scheduler.nextToken(ctx)
    if not emit(ctx, token, a1, a2, a3, a4) then
        return 0
    end
    local action = ctx._pendingAction
    action.active, action.token, action.reemit, action.onDone, action.hostEpoch = true, token, reemit, onDone, ctx.hostEpoch
    action[1], action[2], action[3] = a1, a2, a3
    if a4 ~= nil then
        action[4] = a4
    end
    return token
end

-- Event-driven states use the same cancellation and handoff rules as runAction.
-- Deliver completion after inbound dispatch, alongside coroutine resumptions.
function Scheduler.startAction(ctx: Context, emit: EmitFn, reemit: EmitFn?, onDone: Entity.ActionDoneFn,
    a1: any?, a2: any?, a3: any?, a4: any?): boolean
    if not canSchedule(ctx) then
        return false
    end
    assert(not ctx._co and (not ctx._resumeKind or ctx._resumeKind == "Skip"), "Action requires an event-driven state")
    return beginAction(ctx, emit, reemit, onDone, a1, a2, a3, a4) ~= 0
end

function Scheduler.runAction(ctx: Context, emit: EmitFn, reemit: EmitFn?, a1: any?, a2: any?, a3: any?, a4: any?): (number, number)
    if not canSchedule(ctx) then
        return Core.ActionResult.Failed, 0
    end
    checkWait(ctx)
    local token = beginAction(ctx, emit, reemit, nil, a1, a2, a3, a4)
    if token == 0 then
        return Core.ActionResult.Failed, 0
    end
    local wait = ctx._wait
    wait.state, wait.token, wait.hostEpoch = "Token", token, ctx.hostEpoch
    local result = coroutine.yield(WAITING)
    return result, token
end

local function onTimer(ctx: Context)
    ctx._wait.timer = false
    wake(ctx, nil)
end

function Scheduler.wait(ctx: Context, seconds: number)
    if not canSchedule(ctx) then
        return
    end
    checkWait(ctx)
    assert(seconds >= 0, "Invalid wait duration")
    ctx._wait.timer = Timer.schedule(Clock.now + seconds, false, onTimer, ctx)
    ctx._wait.state = "Timer"
    coroutine.yield(WAITING)
end

function Scheduler.waitFrames(ctx: Context, frames: number)
    if not canSchedule(ctx) then
        return
    end
    checkWait(ctx)
    assert(frames >= 0 and frames == math.floor(frames), "Invalid frame count")
    ctx._wait.timer = Timer.schedule(Clock.stepCount + math.max(1, frames), true, onTimer, ctx)
    ctx._wait.state = "Timer"
    coroutine.yield(WAITING)
end

function Scheduler.waitEvent(ctx: Context, name: string | number, timeout: number?): Entity.Payload?
    if not canSchedule(ctx) then
        return nil
    end
    checkWait(ctx)
    table.clear(ctx._waitPayload)
    if timeout ~= nil then
        assert(timeout >= 0, "Invalid event timeout")
        ctx._wait.timer = Timer.schedule(Clock.now + timeout, false, onTimer, ctx)
    end
    ctx._wait.state, ctx._wait.event = "Event", name
    return coroutine.yield(WAITING)
end

local function copyPayload(dst: { [any]: any }, children: { [any]: Entity.PayloadCopy },
    src: { [any]: any }, fields: { any }?, arraysOnly: boolean)
    if dst == src then
        return
    end
    table.clear(dst)
    local count = if fields then #fields else #src
    for i = 1, count do
        local key = if fields then fields[i] else i
        local value = src[key]
        if type(value) == "table" then
            local child = children[key]
            if not child then
                child = { values = {}, children = {}, keys = {} }
                children[key] = child
            end
            local keys = if arraysOnly then nil else Ordered.keys(value, nil, child.keys)
            copyPayload(child.values, child.children, value, keys, arraysOnly)
            value = child.values
        end
        dst[key] = value
    end
end

function Scheduler.event(ctx: Context, name: string, payload: Entity.Payload, nameId: number?,
    fields: { string }?, wireMeta: Shape.Meta?)
    local wait = rawget(ctx, "_wait")
    if wait and wait.state == "Event" and (wait.event == name or wait.event == nameId) then
        if wireMeta then
            local slots = ctx._waitWirePayloads
            local id = wireMeta.MessageId
            local snapshot = slots[id]
            if not snapshot then
                snapshot = {}
                slots[id] = snapshot
            end
            Shape.copy(wireMeta.Fields, snapshot, payload)
            wake(ctx, snapshot)
        else
            copyPayload(ctx._waitPayload, ctx._waitPayloadChildren, payload, Ordered.keys(payload, fields),
                not Ordered.hasLegacyEnumeration)
            wake(ctx, ctx._waitPayload)
        end
    end
end

local function isEpochInRange(epoch: number, first: number, last: number): boolean
    return epoch ~= 0 and (epoch - first) % 65535 <= (last - first) % 65535
end

function Scheduler.actionDone(ctx: Context, token: number, epoch: number, result: number): boolean
    local action = rawget(ctx, "_pendingAction") :: PendingActionSlot?
    if action and action.active and action.token == token and action.hostEpoch ~= 0
        and (action.hostEpoch == epoch or (action.continuedMinEpoch and isEpochInRange(epoch, action.continuedMinEpoch, action.hostEpoch))) then
        complete(ctx, result)
        return true
    end
    if Debug.isEnabled() then
        Debug.ghostEventsDropped += 1
    end
    return false
end

function Scheduler.migrate(ctx: Context, token: number, prevEpoch: number, newEpoch: number, policy: number)
    local action = rawget(ctx, "_pendingAction") :: PendingActionSlot?
    if not action or not action.active or action.token ~= token then
        return
    end
    local wait = rawget(ctx, "_wait")
    if policy == Core.MigrationHandoffPolicy.ContinueExisting then
        if action.reemitEpoch and action.reemitEpoch ~= 0 then
            action.reemitEpoch = newEpoch
        else
            action.continuedMinEpoch = action.continuedMinEpoch or prevEpoch
            action.hostEpoch = newEpoch
            if wait then
                wait.continuedMinEpoch, wait.hostEpoch = action.continuedMinEpoch, newEpoch
            end
        end
    elseif policy == Core.MigrationHandoffPolicy.Reemit and action.reemit then
        action.hostEpoch = 0
        action.continuedMinEpoch = nil
        if wait then
            wait.hostEpoch, wait.continuedMinEpoch = 0, 0
        end
        local queuedEpoch = action.reemitEpoch
        action.reemitEpoch = newEpoch
        if queuedEpoch == nil then
            table.insert(reemits, ctx.id)
        end
    else
        complete(ctx, Core.ActionResult.Cancelled)
    end
end

function Scheduler.interrupt(ctx: Context): number
    local action = rawget(ctx, "_pendingAction") :: PendingActionSlot?
    local token = 0
    if action then
        token = action.completedToken or 0
        action.completedToken = 0
        if action.active then
            token = action.token
            if not Schema.core().write_CancelAction(Wire.out, ctx.id, token) then
                table.insert(cancelIds, ctx.id)
                table.insert(cancelTokens, token)
            end
            Entity.clearAction(action)
        end
    end
    clearWait(ctx)
    if ctx._resumeKind then
        -- Leave the queued ID in place so a replacement state can use it.
        ctx._resumeKind = "Skip"
    end
    ctx._resumeValue = false
    local co = ctx._co
    if co then
        coroutine.close(co)
        ctx._co = nil
    end
    local payload = rawget(ctx, "_waitPayload")
    if payload then
        table.clear(payload)
    end
    return token
end

function Scheduler.flushPendingCancels()
    local remaining = 0
    local blocked = false
    local size = #cancelIds
    for i = 1, size do
        local id, token = cancelIds[i], cancelTokens[i]
        if blocked or not Schema.core().write_CancelAction(Wire.out, id, token) then
            blocked = true
            remaining += 1
            cancelIds[remaining], cancelTokens[remaining] = id, token
        end
    end
    for i = size, remaining + 1, -1 do
        cancelIds[i], cancelTokens[i] = nil, nil
    end
end

local function flushReemits()
    for _, id in ipairs(reemits) do
        local ctx = Entity.find(id)
        if ctx then
            local action = ctx._pendingAction
            local epoch = action.reemitEpoch
            action.reemitEpoch = nil
            local emit = action.reemit
            if epoch and epoch ~= 0 and action.active and emit then
                if ctx.hostEpoch ~= epoch then
                    complete(ctx, Core.ActionResult.Cancelled)
                else
                    local ok, emitted = pcall(emit, ctx, action.token, action[1], action[2], action[3], action[4])
                    if not ok then
                        onFault(ctx, emitted)
                    elseif emitted then
                        action.hostEpoch = epoch
                        local wait = rawget(ctx, "_wait")
                        if wait then
                            wait.hostEpoch = epoch
                        end
                    else
                        complete(ctx, Core.ActionResult.Failed)
                    end
                end
            end
        end
    end
    table.clear(reemits)
end

local function resume(ctx: Context, co: thread, ...: any)
    local ok, marker, nextState = coroutine.resume(co, ...)
    if not ok then
        onFault(ctx, Debug.traceback(marker, co))
    elseif marker == POOL_IDLE_RESULT then
        local ready, idleMarker = coroutine.resume(co)
        assert(ready and idleMarker == POOL_IDLE, "Coroutine did not return to POOL_IDLE")
        ctx._co = nil
        table.insert(idle, co)
        if nextState ~= nil then
            onResult(ctx, nextState)
        end
    elseif marker ~= WAITING or not ctx._wait.state then
        onFault(ctx, "State coroutine yielded without a Scheduler wait")
    end
end

function Scheduler.flushResumes()
    flushReemits()
    for _, id in ipairs(resumes) do
        local ctx = Entity.find(id)
        if ctx then
            local kind, stored = ctx._resumeKind, ctx._resumeValue
            local value = if stored == NO_RESUME_VALUE then nil else stored
            ctx._resumeKind, ctx._resumeValue = false, false
            local action = rawget(ctx, "_pendingAction") :: PendingActionSlot?
            if action then
                action.completedToken = 0
            end
            if not ctx._faulted then
                if kind == "Start" then
                    local co = acquire()
                    ctx._co = co
                    resume(ctx, co, value, ctx)
                elseif kind == "Wake" and ctx._co then
                    resume(ctx, ctx._co, value)
                elseif type(kind) == "function" then
                    local ok, message = Debug.protect(kind, ctx, value)
                    if not ok then
                        onFault(ctx, message)
                    end
                end
            end
        end
    end
    table.clear(resumes)
end

return Scheduler

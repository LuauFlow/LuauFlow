--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Presentation = require("@luauflow-gen/CorePresentation.buffer.gen")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local Host = require("@luauflow/host")
local LF = require("@luauflow/core")
local Pool = require("@luauflow/pool")
local Scheduler = require("@luauflow/scheduler")
local Schema = require("@luauflow/schema")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")

local Mirror = { Flags = Presentation.StateFlags }
type Context = Entity.EntityContext
type Synced = Entity.Synced

local function protocol(): typeof(Presentation)
    return (Schema.protocol("CorePresentation") :: any) or Presentation
end

local defaultState: Synced = table.freeze({ flags = 0, stance = 0, actionId = 0, counter = 0, lookAt = 0 })
local statePool = Pool.new(function(): Synced
    return table.clone(defaultState)
end, function(state: Synced)
    state.flags, state.stance, state.actionId, state.counter, state.lookAt = 0, 0, 0, 0, 0
end)

local dirtyIds: { number } = {}
local dirtyEpoch: { [number]: number } = {}
local dirtyIndex: { [number]: number } = {}

local function invalidate(id: number)
    local index = dirtyIndex[id]
    if index then
        local last = #dirtyIds
        if index < last then
            local moved = dirtyIds[last]
            dirtyIds[index], dirtyIndex[moved] = moved, index
        end
        dirtyIds[last], dirtyIndex[id], dirtyEpoch[id] = nil, nil, nil
    end
end

local function markDirty(ctx: Context)
    local id, epoch = ctx.id, ctx.hostEpoch
    if dirtyEpoch[id] ~= epoch then
        invalidate(id)
        table.insert(dirtyIds, id)
        dirtyIndex[id], dirtyEpoch[id] = #dirtyIds, epoch
    end
end

local function resetBaseline(ctx: Context)
    if ctx.synced then
        invalidate(ctx.id)
        ctx._syncedSentEpoch = 0
        markDirty(ctx)
    end
end

local function onSpawn(ctx: Context)
    if Schema.protocol("CorePresentation") then
        ctx.synced = defaultState
        resetBaseline(ctx)
    end
end

-- Intrusive observer lists keyed by generation-bearing EntityId. One observer
-- has at most one target, so changing targets never allocates a per-target table.
local firstObserver: { [number]: number } = {}
local previousObserver: { [number]: number } = {}
local nextObserver: { [number]: number } = {}
local bindings = Host.bindings
local resolve = if bindings then bindings.native.resolveHandleInfo else nil

local function unlinkObserver(id: number, target: number)
    if target == 0 then return end
    local prev, following = previousObserver[id], nextObserver[id]
    if prev then
        nextObserver[prev] = following
    else
        firstObserver[target] = following
    end
    if following then previousObserver[following] = prev end
    previousObserver[id], nextObserver[id] = nil, nil
end

local function onDespawn(ctx: Context)
    local id = ctx.id
    if ctx.synced then unlinkObserver(id, ctx.synced.lookAt) end
    while firstObserver[id] do
        local observerId = firstObserver[id]
        local observer = Entity.find(observerId)
        unlinkObserver(observerId, id)
        if observer and observer.synced and observer.synced.lookAt == id then
            observer.synced.lookAt = 0
            markDirty(observer)
        end
    end
    invalidate(id)
    if ctx.synced and ctx.synced ~= defaultState then
        Pool.release(statePool, ctx.synced)
    end
    if ctx._syncedSent then
        Pool.release(statePool, ctx._syncedSent)
    end
    ctx.synced, ctx._syncedSent = nil, nil
    ctx._syncedSentEpoch, ctx._activePresentationToken = 0, 0
end

local function onReset(ctx: Context)
    if ctx.synced and ctx.synced ~= defaultState then
        ctx.synced.actionId = 0
        ctx._activePresentationToken = 0
    end
    resetBaseline(ctx)
end

local function stateFor(ctx: Context): Synced
    local state = ctx.synced
    assert(state, "Entity has no CorePresentation mirror")
    return state
end

local function mutableState(ctx: Context, state: Synced): Synced
    if state == defaultState then
        state = Pool.acquire(statePool)
        ctx.synced = state
    end
    return state
end

function Mirror.setFlag(ctx: Context, flag: number, enabled: boolean)
    local state = stateFor(ctx)
    local flags = if enabled then bit32.bor(state.flags, flag) else bit32.band(state.flags, bit32.bnot(flag))
    if flags ~= state.flags then
        mutableState(ctx, state).flags = flags
        markDirty(ctx)
    end
end

function Mirror.setStance(ctx: Context, stance: number)
    assert(stance >= 0 and stance <= 15 and stance == math.floor(stance), "Invalid stance")
    local state = stateFor(ctx)
    if stance ~= state.stance then
        mutableState(ctx, state).stance = stance
        markDirty(ctx)
    end
end

function Mirror.setLookAt(ctx: Context, target: number)
    assert(target >= 0 and target <= 281474976710655 and target == math.floor(target), "Invalid LookAt EntityId")
    local state = stateFor(ctx)
    if target ~= state.lookAt then
        local id = ctx.id
        unlinkObserver(id, state.lookAt)
        if target ~= 0 then
            local head = firstObserver[target]
            if head then previousObserver[head] = id end
            nextObserver[id], firstObserver[target] = head, id
        end
        mutableState(ctx, state).lookAt = target
        markDirty(ctx)
    end
end

function Mirror.beginActiveAction(ctx: Context, token: number, actionId: number)
    assert(token ~= 0 and actionId > 0 and actionId <= 255 and actionId == math.floor(actionId), "Invalid presentation action")
    local state = mutableState(ctx, stateFor(ctx))
    state.actionId, state.counter = actionId, (state.counter + 1) % 256
    ctx._activePresentationToken = token
    markDirty(ctx)
end

function Mirror.endActiveActionByToken(ctx: Context, token: number)
    local state = ctx.synced
    if state and state ~= defaultState and token ~= 0 and ctx._activePresentationToken == token then
        state.actionId = 0
        ctx._activePresentationToken = 0
        markDirty(ctx)
    end
end

local function emitPlay(ctx: Context, token: number, name: number, rate: number, actionId: number): boolean
    if not protocol().write_PlayAction(Wire.out, ctx.id, token, name, rate) then
        return false
    end
    Mirror.beginActiveAction(ctx, token, actionId)
    return true
end

function Mirror.playAction(ctx: Context, name: number, playRateMilli: number?): number
    local lookup = LF.actionId
    if not lookup or not ctx.synced then
        return Core.ActionResult.Failed
    end
    local actionId, rate = lookup(name), playRateMilli or 1000
    if actionId == 0 then
        return Core.ActionResult.Failed
    end
    assert(rate == math.floor(rate) and rate > -math.huge and rate < math.huge, "Invalid playRateMilli")
    local result, token = Scheduler.runAction(ctx, emitPlay, emitPlay, name, math.clamp(rate, 1, 65535), actionId)
    Mirror.endActiveActionByToken(ctx, token)
    return result
end

function Mirror.flushDirty()
    local index = 1
    while index <= #dirtyIds do
        local id = dirtyIds[index]
        local ctx = Entity.find(id)
        local current = if ctx then ctx.synced else nil
        local sent = if ctx then ctx._syncedSent or defaultState else defaultState
        -- The registry may already have dropped a target whose lifecycle
        -- message is still queued behind this frame's inbound budget.
        if current and current.lookAt ~= 0 and resolve and not resolve(current.lookAt) then
            unlinkObserver(id, current.lookAt)
            current.lookAt = 0
        end
        if not ctx or not current or dirtyEpoch[id] ~= ctx.hostEpoch then
            invalidate(id)
        elseif ctx._syncedSentEpoch == ctx.hostEpoch and current.flags == sent.flags and current.stance == sent.stance
            and current.actionId == sent.actionId and current.counter == sent.counter and current.lookAt == sent.lookAt then
            invalidate(id)
        elseif protocol().write_SetSyncedState(Wire.out, id, current.flags, current.stance, current.actionId, current.counter, 0, current.lookAt) then
            if current ~= defaultState then
                if sent == defaultState then
                    sent = Pool.acquire(statePool)
                    ctx._syncedSent = sent
                end
                sent.flags, sent.stance, sent.actionId = current.flags, current.stance, current.actionId
                sent.counter, sent.lookAt = current.counter, current.lookAt
            end
            ctx._syncedSentEpoch = ctx.hostEpoch
            invalidate(id)
        else
            index += 1
        end
    end
end

Entity.onSpawn(onSpawn)
Entity.onDespawn(onDespawn)
Entity.onHostMigrated(resetBaseline)
Entity.onReset(onReset)
HFSM.onStateExit(Mirror.endActiveActionByToken)
Step.onPostStep(Mirror.flushDirty)

return Mirror

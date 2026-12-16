--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Pool = require("@luauflow/pool")
local Timer = require("@luauflow/timer")
local Debug = require("@luauflow/debug")

local Mapping = require("@luauflow/mapping")

local Entity = {}

export type Payload = { [string]: any }
export type WireSlot = { values: Payload, [any]: any }
export type PayloadCopy = {
    values: { [any]: any },
    children: { [any]: PayloadCopy },
    keys: { any },
}
export type EmitFn = (EntityContext, number, any, any, any, any) -> boolean
export type ActionDoneFn = (EntityContext, number) -> ()
export type TerminalWriter = (EntityContext, any, any, any, any) -> boolean
type TerminalSlot = {
    ctx: EntityContext,
    fallback: TerminalWriter?,
    fallbackResult: any,
    writer: TerminalWriter?,
    a1: any, a2: any, a3: any, a4: any,
    previous: TerminalSlot?, nextSlot: TerminalSlot?,
    retries: number,
    delivered: boolean,
}
export type EventHandler = (EntityContext, Payload) -> string?
export type Batch = {
    count: number,
    read: (Batch, number, Payload) -> boolean,
    forward: (Batch, number) -> boolean,
}
export type BatchHandler = (EntityContext, Batch) -> string?
export type EventPlan = {
    handler: string | EventHandler | Mapping.Spec,
    batch: BatchHandler?,
}
export type StateNode = {
    nameId: number,
    path: string,
    depth: number,
    parent: StateNode?,
    initial: StateNode?,
    enter: ((EntityContext, string?) -> ())?,
    exit: ((EntityContext) -> ())?,
    run: ((EntityContext) -> string?)?,
    on: { [string]: string | EventHandler | Mapping.Spec }?,
    events: { [string]: EventPlan }?,
}
export type MapBinding = { event: string, spec: Mapping.Spec }
export type Machine = {
    mappings: { MapBinding }?,
    name: string,
    blackboard: Payload | ((EntityContext) -> Payload)?,
    blackboardFields: { string }?,
    onDespawn: ((EntityContext) -> ())?,
    initial: StateNode,
    states: { [string]: StateNode },
}
export type WaitSlot = {
    kind: string?,
    state: string | false,
    token: number,
    hostEpoch: number,
    continuedMinEpoch: number,
    timerId: Timer.Entry?,
    eventName: (string | number)?,
    timer: Timer.Entry | false,
    event: string | number | false,
}
export type PendingActionSlot = {
    [number]: any,
    active: boolean,
    token: number,
    reemit: EmitFn?,
    onDone: ActionDoneFn?,
    hostEpoch: number,
    continuedMinEpoch: number?,
    reemitEpoch: number?,
    completedToken: number?,
}
export type Synced = {
    flags: number,
    stance: number,
    actionId: number,
    counter: number,
    lookAt: number,
}
export type EntityContext = {
    id: number,
    script: number?,
    handle: any,
    host: number,
    hostEpoch: number,
    machine: Machine,
    active: { StateNode },
    bb: Payload,
    spawnFlags: number,
    seed: number,
    _wait: WaitSlot,
    _waitPayload: Payload,
    _directSnapshot: PayloadCopy,
    _waitWirePayloads: { [number]: Payload },
    _waitWireStorage: { [number]: { [any]: any } },
    _waitPayloadChildren: { [any]: PayloadCopy },
    _nextToken: number,
    _co: thread?,
    _pendingAction: PendingActionSlot,
    _pendingTerminal: TerminalSlot?,
    _pendingReemitEpoch: number,
    _resumeKind: (string | ActionDoneFn | false)?,
    _resumeValue: any,
    _transitionFrame: number,
    _transitionCount: number,
    _despawning: boolean?,
    _dead: boolean?,
    _faulted: boolean,
    _error: any,
    synced: Synced?,
    _syncedSent: Synced?,
    _syncedSentEpoch: number,
    _activePresentationToken: number,
}

type Hook = (EntityContext) -> ()
local spawnHooks: { Hook } = {}
local despawnHooks: { Hook } = {}
local migrationHooks: { Hook } = {}
local resetHooks: { Hook } = {}
local entities: { [number]: EntityContext } = {}
local terminalHead: TerminalSlot? = nil
local terminalTail: TerminalSlot? = nil
local MaxTerminalAttempts = 8

local defaults: { [string]: number | boolean } = {
    _nextToken = 0, _transitionFrame = -1, _transitionCount = 0, _faulted = false,
    _syncedSentEpoch = 0, _activePresentationToken = 0,
}
table.freeze(defaults)
local defaultBlackboardMetatable = table.freeze({})
local waitFields: { [string]: string } = table.freeze({ kind = "state", timerId = "timer", eventName = "event" })
local waitMetatable = table.freeze({
    __index = function(wait: {}, key: string): any
        local field = waitFields[key]
        return if field then rawget(wait, field) or nil else nil
    end,
    __newindex = function(wait: {}, key: string, value: any)
        local field = waitFields[key]
        if field then
            rawset(wait, field, if value == nil then false else value)
        else
            rawset(wait, key, value)
        end
    end,
})

local contextMetatable = table.freeze({
    __index = function(ctx: {}, key: string): any
        local slot: any
        if key == "_wait" then
            -- Keep the hash keys alive between waits. Clearing them with nil makes GC reclaim them.
            slot = setmetatable({
                token = 0, hostEpoch = 0, continuedMinEpoch = 0, state = false, timer = false, event = false,
            }, waitMetatable)
        elseif key == "_pendingAction" then
            -- Reserve the optional handoff fields on first use. They are populated while actions are in flight.
            slot = {
                nil, nil, nil, nil,
                active = false, token = 0, hostEpoch = 0,
                reemit = nil, onDone = nil, continuedMinEpoch = nil, reemitEpoch = nil, completedToken = 0,
            }
        elseif key == "bb" then
            slot = setmetatable({}, defaultBlackboardMetatable)
        elseif key == "_directSnapshot" then
            slot = { values = {}, children = {}, keys = {} }
        elseif key == "_waitPayload" or key == "_waitPayloadChildren" or key == "_waitWirePayloads" or key == "_waitWireStorage" then
            slot = {}
        elseif key == "_pendingReemitEpoch" then
            local action: PendingActionSlot? = rawget(ctx, "_pendingAction")
            return if action then action.reemitEpoch or 0 else 0
        else
            return defaults[key]
        end
        rawset(ctx, key, slot)
        return slot
    end,
})

local contexts = Pool.new(function(): EntityContext
    return setmetatable({ active = table.create(1) }, contextMetatable) :: any
end, nil)

local function getOrCreateTerminal(ctx: EntityContext): TerminalSlot
    local slot = rawget(ctx, "_pendingTerminal") :: TerminalSlot?
    if slot then return slot end
    local newSlot: TerminalSlot = { ctx = ctx, retries = 0, delivered = false }
    ctx._pendingTerminal = newSlot
    return newSlot
end

local function unlinkTerminal(slot: TerminalSlot)
    local previous, nextSlot = slot.previous, slot.nextSlot
    if previous then previous.nextSlot = nextSlot else terminalHead = nextSlot end
    if nextSlot then nextSlot.previous = previous else terminalTail = previous end
    slot.previous, slot.nextSlot, slot.writer = nil, nil, nil
    slot.a1, slot.a2, slot.a3, slot.a4 = nil, nil, nil, nil
end

function Entity.queueTerminal(ctx: EntityContext, writer: TerminalWriter, a1: any?, a2: any?, a3: any?, a4: any?): boolean
    if ctx._dead or ctx._despawning then return false end
    local slot = getOrCreateTerminal(ctx)
    if slot.writer or slot.delivered then return false end
    slot.writer, slot.a1, slot.a2, slot.a3, slot.a4 = writer, a1, a2, a3, a4
    local tail = terminalTail
    slot.previous = tail
    if tail then tail.nextSlot = slot else terminalHead = slot end
    terminalTail = slot
    return true
end

function Entity.queueFaultTerminal(ctx: EntityContext)
    local slot = rawget(ctx, "_pendingTerminal") :: TerminalSlot?
    if not slot then return end
    local writer = slot.fallback
    if writer and not slot.delivered then
        if slot.writer then
            slot.writer, slot.a1, slot.a2, slot.a3, slot.a4 = writer, slot.fallbackResult, nil, nil, nil
        else
            Entity.queueTerminal(ctx, writer, slot.fallbackResult)
        end
    end
end

function Entity.setTerminalFallback(ctx: EntityContext, writer: TerminalWriter, result: any)
    if ctx._dead or ctx._despawning then return end
    local slot = getOrCreateTerminal(ctx)
    slot.fallback, slot.fallbackResult = writer, result
    if ctx._faulted then Entity.queueFaultTerminal(ctx) end
end

function Entity.flushTerminals()
    while terminalHead do
        local slot = terminalHead
        local writer = assert(slot.writer)
        if not writer(slot.ctx, slot.a1, slot.a2, slot.a3, slot.a4) then
            slot.retries += 1
            -- An undeliverable terminal must fail the frame and notify the host.
            assert(slot.retries < MaxTerminalAttempts, "Entity terminal could not be delivered after 8 attempts")
            return
        end
        slot.delivered = true
        unlinkTerminal(slot)
    end
end

function Entity.find(id: number): EntityContext?
    return entities[id]
end

function Entity.create(id: number, handle: any, host: number, epoch: number, machine: Machine, flags: number, seed: number, script: number?): EntityContext
    assert(id ~= 0 and epoch ~= 0 and not entities[id], "Invalid or duplicate entity")
    local ctx = Pool.acquire(contexts)
    ctx._dead = nil
    ctx.id, ctx.handle, ctx.host, ctx.hostEpoch = id, handle, host, epoch
    ctx.machine, ctx.spawnFlags, ctx.seed = machine, flags, seed
    ctx.script = script
    entities[id] = ctx
    return ctx
end

function Entity.live(): { [number]: EntityContext }
    return entities
end

function Entity.debugSnapshot(id: number): (number, number, number, boolean, string?, Synced?)
    local ctx = entities[id]
    if not ctx then
        return 0, 0, 0, false, nil, nil
    end
    local node = ctx.active[#ctx.active]
    local action = rawget(ctx, "_pendingAction") :: PendingActionSlot?
    local message = ctx._error
    return if node then node.nameId else 0, if action and action.active then action.token else 0,
        ctx.hostEpoch, ctx._faulted, if type(message) == "string" then message else nil, ctx.synced
end

function Entity.clearAction(action: PendingActionSlot)
    action.active, action.token, action.reemit = false, 0, nil
    action.onDone, action.hostEpoch, action.continuedMinEpoch = nil, 0, nil
    action[1], action[2], action[3] = nil, nil, nil
    if action[4] ~= nil then
        action[4] = nil
    end
    -- A queued reemit still has to consume its entry even if the action exited.
    if action.reemitEpoch then
        action.reemitEpoch = 0
    end
end

-- A callback may freeze the borrowed table or install a metatable.
-- Reuse only plain writable storage, including during failure cleanup.
function Entity.resetPayload(value: Payload): Payload
    if table.isfrozen(value) or getmetatable(value :: any) ~= nil then return {} end
    table.clear(value)
    return value
end

function Entity.release(ctx: EntityContext)
    entities[ctx.id] = nil
    local active = ctx.active
    local wait = rawget(ctx, "_wait") :: WaitSlot?
    local action = rawget(ctx, "_pendingAction") :: PendingActionSlot?
    local terminal = rawget(ctx, "_pendingTerminal") :: TerminalSlot?
    if terminal then
        if terminal.writer then unlinkTerminal(terminal) end
        terminal.fallback, terminal.fallbackResult = nil, nil
        terminal.retries, terminal.delivered = 0, false
    end
    local blackboard: Payload? = rawget(ctx, "bb")
    local payload, children = rawget(ctx, "_waitPayload"), rawget(ctx, "_waitPayloadChildren")
    table.clear(active)
    if blackboard and getmetatable(blackboard :: any) == defaultBlackboardMetatable then
        table.clear(blackboard)
    else
        blackboard = nil
    end
    if wait then
        if wait.timer then
            Timer.cancel(wait.timer)
        end
        table.clear(wait)
        wait.token, wait.hostEpoch, wait.continuedMinEpoch = 0, 0, 0
        wait.state, wait.timer, wait.event = false, false, false
    end
    if action then
        table.clear(action)
        action.active, action.token, action.hostEpoch = false, 0, 0
    end
    if children then
        table.clear(children)
    end
    if payload then
        payload = Entity.resetPayload(payload)
    end
    table.clear(ctx)
    -- Retain cleared storage for respawns, including contexts that never needed any slots.
    ctx._dead = true
    ctx.active = active
    if terminal then ctx._pendingTerminal = terminal end
    rawset(ctx, "bb", blackboard)
    rawset(ctx, "_wait", wait)
    rawset(ctx, "_pendingAction", action)
    rawset(ctx, "_waitPayload", payload)
    rawset(ctx, "_waitPayloadChildren", children)
    Pool.release(contexts, ctx)
end

function Entity.onSpawn(fn: Hook) table.insert(spawnHooks, fn) end
function Entity.onDespawn(fn: Hook) table.insert(despawnHooks, fn) end
function Entity.onHostMigrated(fn: Hook) table.insert(migrationHooks, fn) end
function Entity.onReset(fn: Hook) table.insert(resetHooks, fn) end

local function invoke(hooks: { Hook }, ctx: EntityContext)
    local firstError: any = nil
    for _, hook in ipairs(hooks) do
        local ok, message = Debug.protect(hook, ctx)
        if not ok and firstError == nil then
            firstError = message or "Entity hook failed"
        end
    end
    if firstError ~= nil then
        error(firstError, 0)
    end
end

function Entity.spawned(ctx: EntityContext) invoke(spawnHooks, ctx) end
function Entity.despawned(ctx: EntityContext) invoke(despawnHooks, ctx) end
function Entity.migrated(ctx: EntityContext) invoke(migrationHooks, ctx) end
function Entity.reset(ctx: EntityContext) invoke(resetHooks, ctx) end

return Entity

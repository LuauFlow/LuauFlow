--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Clock = require("@luauflow/clock")
local Debug = require("@luauflow/debug")
local Entity = require("@luauflow/entity")
local Host = require("@luauflow/host")
local LF = require("@luauflow/core")
local Ordered = require("@luauflow/ordered")
local Pool = require("@luauflow/pool")
local Snapshot = require("@luauflow/payload_snapshot")
local Scheduler = require("@luauflow/scheduler")

local Mapping = require("@luauflow/mapping")
local HFSM = { map = Mapping.map, addI32 = Mapping.addI32, subI32 = Mapping.subI32 }
type Context = Entity.EntityContext
export type Machine = Entity.Machine
export type StateNode = Entity.StateNode
export type Handlers = { [string]: string | Entity.EventHandler | Mapping.Spec }
export type Batch = Entity.Batch
export type BatchHandlers = { [string]: Entity.BatchHandler }
export type State = {
    initial: string?,
    children: { [string]: State }?,
    childNames: { string }?,
    enter: ((Context, string?) -> ())?,
    exit: ((Context) -> ())?,
    run: ((Context) -> string?)?,
    on: Handlers?,
    onBatch: BatchHandlers?,
    eventNames: { string }?,
}
export type Definition = {
    name: string,
    initial: string,
    states: { [string]: State },
    stateNames: { string }?,
    blackboard: Entity.Payload | ((Context) -> Entity.Payload)?,
    blackboardFields: { string }?,
    onDespawn: ((Context) -> ())?,
}

type ExitHook = (Context, number) -> ()
type Work = { id: number, target: string?, event: string?, snapshot: Entity.PayloadCopy, path: { any } }
local exitHooks: { ExitHook } = {}
type Registration = { machine: Machine, owner: string? }
type Migration = { ctx: Context, machine: Machine }
local batchOwner: Context? = nil
local batchTarget: string? = nil
local batchEvent: number? = nil
type Reload = { registrations: { [number]: Registration }, prepared: { [number]: Registration }?, migrations: { Migration }? }
local machines: { [number]: Registration } = {}
local reload: Reload? = nil
local pendingMigrations: { Migration }? = nil
local work: { Work } = {}
local workPool = Pool.new(function(): Work
    return { id = 0, target = nil, event = nil, snapshot = Snapshot.new(), path = {} }
end, function(item: Work)
    item.target, item.event = nil, nil
    Snapshot.clear(item.snapshot)
    table.clear(item.path)
end)

local function compileStates(
    states: { [string]: State },
    stateNames: { string }?,
    parent: StateNode?,
    paths: { [string]: StateNode },
    visiting: { [State]: boolean },
    transitionTargets: { string }, mappings: { Entity.MapBinding }
)
    local names = Ordered.keys(states, stateNames)
    if stateNames then
        names = table.clone(names)
        table.sort(names)
    end
    for _, name in ipairs(names) do
        local state = states[name]
        assert(state and #name > 0 and not string.find(name, ".", 1, true), "Invalid state name")
        assert(not visiting[state], "Cyclic state definition")
        visiting[state] = true
        local path = if parent then parent.path .. "." .. name else name
        assert(not paths[path], "Duplicate state name: " .. path)
        -- A leaf's immutable lookup follows the active path, including after remap.
        local events: { [string]: Entity.EventPlan } = if parent and parent.events then table.clone(parent.events) else {}
        local handlers: Handlers? = nil
        if state.on then
            local indexed: Handlers = {}
            for _, event in ipairs(Ordered.keys(state.on, state.eventNames)) do
                local handler = state.on[event]
                assert(handler, "Missing event handler: " .. event)
                indexed[event] = handler
                -- Overriding a row handler must also shadow any inherited batch.
                local batch = if state.onBatch then state.onBatch[event] else nil
                if batch then assert(type(batch) == "function" and type(handler) ~= "table", "Invalid batch handler or mapping conflict") end
                if type(handler) == "table" then
                    table.insert(mappings, table.freeze({ event = event, spec = handler }))
                end
                events[event] = table.freeze({
                    handler = handler, batch = if type(handler) == "function" then batch else nil,
                })
                if type(handler) == "string" then
                    table.insert(transitionTargets, handler)
                end
            end
            handlers = table.freeze(indexed)
        end
        local node: StateNode = {
            nameId = LF.name(path), path = path, parent = parent, initial = nil,
            depth = if parent then parent.depth + 1 else 1,
            enter = state.enter, exit = state.exit, run = state.run,
            on = handlers, events = table.freeze(events),
        }
        paths[path] = node
        if state.children then
            compileStates(state.children, state.childNames, node, paths, visiting, transitionTargets, mappings)
            local initial = state.initial
            assert(initial and state.children[initial], "Composite state requires an initial child: " .. path)
            node.initial = paths[path .. "." .. initial]
        else
            assert(state.initial == nil, "Leaf state cannot have an initial child: " .. path)
        end
        table.freeze(node)
        visiting[state] = nil
    end
end

function HFSM.define(definition: Definition): Machine
    local blackboard = definition.blackboard
    local blackboardFields: { string }? = nil
    if type(blackboard) == "table" then
        local template: Entity.Payload = {}
        local fields = Ordered.keys(blackboard, definition.blackboardFields)
        for _, key in ipairs(fields) do
            local value = blackboard[key]
            local kind = typeof(value)
            assert(kind == "number" or kind == "boolean" or kind == "string" or kind == "vector", "Static blackboard fields must be scalar values")
            template[key] = value
        end
        blackboard = table.freeze(template)
        blackboardFields = table.freeze(table.clone(fields))
    end
    local paths: { [string]: StateNode } = {}
    local transitionTargets: { string } = {}
    local mappings: { Entity.MapBinding } = {}
    compileStates(definition.states, definition.stateNames, nil, paths, {}, transitionTargets, mappings)
    local initial = paths[definition.initial]
    assert(initial and initial.parent == nil, "Invalid initial root state")
    for _, target in ipairs(transitionTargets) do
        assert(paths[target], "Unknown transition target: " .. target)
    end
    return table.freeze({
        name = definition.name, initial = initial, states = table.freeze(paths),
        mappings = if #mappings > 0 then table.freeze(mappings) else nil,
        blackboard = blackboard, blackboardFields = blackboardFields, onDespawn = definition.onDespawn,
    })
end

type Prepare = ({ Entity.MapBinding }) -> ()
type Execute = (Mapping.Spec, number, Entity.Payload) -> ()
local prepareMaps: Prepare? = nil
local executeMap: Execute? = nil
local pending: { { Entity.MapBinding } } = {}

function HFSM.configureMappings(prepare: Prepare, execute: Execute)
    assert(not prepareMaps or prepareMaps == prepare, "Mapping driver already installed")
    prepareMaps, executeMap = prepare, execute
    for _, list in ipairs(pending) do prepare(list) end
    table.clear(pending)
end

function HFSM.register(script: number, machine: Machine)
    local owner, candidate = Host.moduleScope()
    local target = if candidate then assert(reload, "No reload transaction").registrations else machines
    assert(script ~= 0 and target[script] == nil, "Invalid or duplicate script registration")
    if not candidate and machine.mappings then
        if prepareMaps then prepareMaps(machine.mappings) else table.insert(pending, machine.mappings) end
    end
    target[script] = { machine = machine, owner = owner }
end

function HFSM.machine(script: number): Machine?
    local candidate = reload
    local registration = (if candidate then candidate.registrations[script] else nil) or machines[script]
    return if registration then registration.machine else nil
end

function HFSM.onStateExit(fn: ExitHook)
    table.insert(exitHooks, fn)
end

local function leaf(node: StateNode): StateNode
    while node.initial do
        node = node.initial
    end
    return node
end

local function enterPath(ctx: Context, node: StateNode, commonDepth: number, reason: string?)
    if node.depth <= commonDepth then
        return
    end
    if node.parent then
        enterPath(ctx, node.parent, commonDepth, reason)
    end
    ctx.active[node.depth] = node
    if node.enter then
        node.enter(ctx, reason)
    end
end

local function start(ctx: Context, node: StateNode)
    if node.run then
        Scheduler.start(ctx, node.run)
    end
end

local function leave(ctx: Context, commonDepth: number)
    local active = ctx.active
    local token = Scheduler.interrupt(ctx)
    local firstError: any = nil
    for i = #active, commonDepth + 1, -1 do
        local node = active[i]
        if node.exit then
            local ok, message = Debug.protect(node.exit, ctx)
            if not ok and firstError == nil then
                firstError = message or "State exit failed"
            end
        end
        for _, hook in ipairs(exitHooks) do
            local ok, message = Debug.protect(hook, ctx, token)
            if not ok and firstError == nil then
                firstError = message or "State exit hook failed"
            end
        end
        token = 0
        active[i] = nil
    end
    if firstError ~= nil then
        error(firstError, 0)
    end
end

function HFSM.fault(ctx: Context, message: any)
    if not ctx._faulted then
        ctx._faulted = true
        ctx._error = if type(message) == "string" then message else Debug.traceback(message)
        pcall(leave, ctx, 0)
        Entity.queueFaultTerminal(ctx)
    end
end

function HFSM.spawn(ctx: Context)
    local blackboard = ctx.machine.blackboard
    if type(blackboard) == "function" then
        ctx.bb = blackboard(ctx)
    elseif blackboard and ctx.machine.blackboardFields then
        for _, key in ipairs(ctx.machine.blackboardFields) do
            ctx.bb[key] = blackboard[key]
        end
    end
    Entity.spawned(ctx)
    local node = leaf(ctx.machine.initial)
    enterPath(ctx, node, 0, nil)
    start(ctx, node)
    Debug.stateChanged(ctx.id, 0, node.nameId, 0)
end

function HFSM.despawn(ctx: Context)
    ctx._despawning = true
    local ok, message = Debug.protect(leave, ctx, 0)
    local cleanup = ctx.machine.onDespawn
    if cleanup then
        local cleaned, cleanupError = Debug.protect(cleanup, ctx)
        if not cleaned and ok then
            ok, message = false, cleanupError
        end
    end
    local notified, hookError = Debug.protect(Entity.despawned, ctx)
    Entity.release(ctx)
    if not ok or not notified then
        return false, if not ok then message else hookError
    end
    return true, nil
end

function HFSM.transition(ctx: Context, path: string, eventId: number?)
    if batchOwner then
        assert(type(path) == "string" and rawequal(batchOwner, ctx) and not batchTarget, "Invalid batch transition")
        batchTarget, batchEvent = path, eventId
        return
    end
    local target = ctx.machine.states[path]
    assert(target, "Unknown transition target")
    local nextLeaf = leaf(target)
    local current = ctx.active[#ctx.active]
    if nextLeaf == current then
        return
    end
    if ctx._transitionFrame ~= Clock.frame then
        ctx._transitionFrame, ctx._transitionCount = Clock.frame, 0
    end
    ctx._transitionCount += 1
    assert(ctx._transitionCount <= 16, "Exceeded 16 state transitions in a frame")

    local common = nextLeaf.parent
    while common and ctx.active[common.depth] ~= common do
        common = common.parent
    end
    local commonDepth = if common then common.depth else 0
    leave(ctx, commonDepth)
    enterPath(ctx, nextLeaf, commonDepth, nil)
    start(ctx, nextLeaf)
    Debug.stateChanged(ctx.id, if current then current.nameId else 0, nextLeaf.nameId, eventId or 0)
end

local function finishBatch(ctx: Context, ok: boolean?, result: any)
    local target, event = batchTarget, batchEvent
    batchOwner, batchTarget, batchEvent = nil, nil, nil
    if ok == nil then return end -- no contiguous run
    if not ok then
        HFSM.fault(ctx, result)
    elseif result ~= nil and type(result) ~= "string" then
        HFSM.fault(ctx, "Invalid batch transition result")
    elseif not ctx._faulted and (target or result) then
        if target and result and target ~= result then
            HFSM.fault(ctx, "Conflicting batch transition")
            return
        end
        local applied, err = Debug.protect(HFSM.transition, ctx, target or result, event)
        if not applied then HFSM.fault(ctx, err) end
    end
end

-- The native binder only succeeds while @luauflow/inbound is loading.
-- No script gets an independent acquire/release operation or a callable driver.
local bindDriver = if Host.bindings then Host.bindings.native.bindBatchDriver else nil
function HFSM.bindBatchDriver(readRow: any, writer: any): any
    local driver = if bindDriver then bindDriver(readRow, writer) else nil
    if not driver then return nil end
    return function(inbound: buffer, cursor: number, remaining: number, ctx: Context,
        handler: Entity.BatchHandler, epoch: number, id: number, target: number): number
        assert(not batchOwner, "Nested batch callback")
        batchOwner = ctx
        local ran, consumed, ok, result = (pcall :: any)(driver, inbound, cursor, remaining,
            ctx, handler, epoch, id, target)
        if not ran then
            batchOwner, batchTarget, batchEvent = nil, nil, nil
            error(consumed, 0)
        end
        finishBatch(ctx, ok, result)
        return consumed or 0
    end
end

function HFSM.assertOutsideBatch()
    assert(not batchOwner, "Nested dispatch during batch")
end

function HFSM.dispatch(ctx: Context, name: string, payload: Entity.Payload, eventId: number?,
    fields: { string }?, wireMeta: any?, captured: Entity.PayloadCopy?, handlerSlot: Entity.WireSlot?)
    if batchOwner then assert(rawequal(batchOwner, ctx), "Foreign entity dispatch during batch") end
    local wait = rawget(ctx, "_wait")
    if wait and wait.state == "Event" then
        Scheduler.event(ctx, name, payload, eventId, fields, wireMeta, captured)
    end
    local active = ctx.active
    local node = active[#active]
    if not node then return end
    local handler: (string | Entity.EventHandler | Mapping.Spec)? = nil
    if node.events then
        local plan = node.events[name]
        handler = if plan then plan.handler else nil
    else
        -- Preserve states supplied directly by external machines.
        for i = #active, 1, -1 do
            local handlers = active[i].on
            if handlers and handlers[name] then
                handler = handlers[name]
                break
            end
        end
    end
    if not handler then return end
    if type(handler) == "table" and wireMeta and handler.input ~= wireMeta.MessageId then return end
    if handlerSlot and wireMeta and type(handler) ~= "string" then
        payload = Snapshot.wire(handlerSlot, wireMeta, payload)
    end
    if type(handler) == "table" then
        assert(executeMap, "Mapping registry unavailable")(handler, ctx.id, payload)
        return
    end
    local target = if type(handler) == "string" then handler else handler(ctx, payload)
    if target then HFSM.transition(ctx, target, eventId) end
end

local function transitionLater(ctx: Context, path: string)
    local item = Pool.acquire(workPool)
    item.id, item.target = ctx.id, path
    table.insert(work, item)
end

function HFSM.post(ctx: Context, name: string, payload: Entity.Payload?, fields: { string }?, shape: Snapshot.Description?)
    local item = Pool.acquire(workPool)
    item.id, item.event = ctx.id, name
    if payload then
        local ok, message = Debug.protect(Snapshot.capture, item.snapshot, item.path, payload, fields, shape)
        if not ok then
            Pool.release(workPool, item)
            error(message, 0)
        end
    end
    table.insert(work, item)
end

function HFSM.flushPendingTransitions()
    for _, item in ipairs(work) do
        local ctx = Entity.find(item.id)
        if ctx and not ctx._faulted then
            local target, event = item.target, item.event
            local ok, message
            if target then
                ok, message = Debug.protect(HFSM.transition, ctx, target)
            else
                ok, message = Debug.protect(HFSM.dispatch, ctx, event :: string, item.snapshot.values, nil, nil, nil, item.snapshot)
            end
            if not ok then
                HFSM.fault(ctx, message)
            end
        end
        Pool.release(workPool, item)
    end
    table.clear(work)
end

function HFSM.remap(ctx: Context, machine: Machine)
    local depth = #ctx.active
    local previous = ctx.active[depth]
    local mapped: StateNode? = nil
    for i = depth, 1, -1 do
        mapped = machine.states[ctx.active[i].path]
        if mapped then
            break
        end
    end
    local node = leaf(mapped or machine.initial)
    if previous and previous.path == node.path and previous.enter == node.enter
        and previous.exit == node.exit and previous.run == node.run then
        ctx.machine = machine
        local ancestor: StateNode? = node
        while ancestor do
            ctx.active[ancestor.depth] = ancestor
            ancestor = ancestor.parent
        end
        return
    end
    local common = node.parent
    -- Keep shared ancestors active and restart the leaf against the new definition.
    while common and (common.depth >= depth or ctx.active[common.depth].path ~= common.path) do
        common = common.parent
    end
    local commonDepth = if common then common.depth else 0
    leave(ctx, commonDepth)
    ctx.machine = machine
    while common do
        ctx.active[common.depth] = common
        common = common.parent
    end
    Entity.reset(ctx)
    enterPath(ctx, node, commonDepth, "reload")
    start(ctx, node)
    if Debug.isEnabled() then
        Debug.stateChanged(ctx.id, if previous then previous.nameId else 0, node.nameId, 0)
    end
end

function HFSM.beginReload()
    reload = { registrations = {} }
end

function HFSM.prepareReload(reloaded: { [string]: boolean }, replacements: { [Machine]: Machine }): number
    local candidate = assert(reload)
    local nextMachines: { [number]: Registration } = {}
    for _, script in ipairs(Ordered.keys(machines)) do
        local registration = machines[script]
        local owner = registration.owner
        if not owner or not reloaded[owner] then
            local replacement = replacements[registration.machine]
            nextMachines[script] = if replacement then { machine = replacement, owner = owner } else registration
        end
    end
    for _, script in ipairs(Ordered.keys(candidate.registrations)) do
        local registration = candidate.registrations[script]
        assert(not nextMachines[script], "Duplicate hot reload script registration: " .. script)
        nextMachines[script] = registration
    end
    local migrations: { Migration } = {}
    local entities = Entity.live()
    for _, id in ipairs(Ordered.keys(entities)) do
        local ctx = entities[id]
        local script = ctx.script
        local registration = if script then nextMachines[script] else nil
        local replacement = if registration then registration.machine else replacements[ctx.machine]
        assert(not script or not machines[script] or replacement, "Reload removed a live script registration: " .. tostring(script))
        if replacement and replacement ~= ctx.machine and not ctx._faulted then
            table.insert(migrations, { ctx = ctx, machine = replacement })
        end
    end
    for _, script in ipairs(Ordered.keys(nextMachines)) do
        local bindings = nextMachines[script].machine.mappings
        if bindings then assert(prepareMaps)(bindings) end
    end
    candidate.prepared, candidate.migrations = nextMachines, migrations
    return #migrations
end

function HFSM.commitReload()
    local candidate = assert(reload)
    machines = assert(candidate.prepared)
    pendingMigrations = candidate.migrations
    reload = nil
end

function HFSM.abortReload()
    reload = nil
end

function HFSM.applyReload()
    local migrations = pendingMigrations
    if not migrations then return end
    pendingMigrations = nil
    for _, migration in ipairs(migrations) do
        local ctx = migration.ctx
        local ok, message = Debug.protect(HFSM.remap, ctx, migration.machine)
        if not ok then
            HFSM.fault(ctx, message)
        end
    end
end

Scheduler.connect(transitionLater, HFSM.fault)

return HFSM

--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local CoreDeterminism = require("@luauflow-gen/CoreDeterminism.buffer.gen")
local CorePresentation = require("@luauflow-gen/CorePresentation.buffer.gen")
local A = require("@luauflow/actions")
local Entity = require("@luauflow/entity")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local P = require("@luauflow/presentation")
local Scheduler = require("@luauflow/scheduler")
local Test = require("@luauflow/test")
local Wire = require("@luauflow/wire")

local equal = Test.equal
local result = Core.ActionResult
local handoff = Core.MigrationHandoffPolicy
local event = LF.name("FrameworkSpecEvent")
local runtimeSignal = LF.name("FrameworkRuntimeDone")
local runtimeScript = LF.name("FrameworkRuntime")
local runtimeAction = LF.name("FrameworkRuntimeAction")
local runtimeRepeat = LF.name("FrameworkRuntimeRepeat")

type Context = Entity.EntityContext

local function register(definition: HFSM.Definition): number
    local id = LF.name(definition.name)
    HFSM.register(id, HFSM.define(definition))
    return id
end

local function context(id: number): Context
    return assert(LF.entity(id))
end

local function wireBoundaries()
    local raw = buffer.create(24)
    local vectors: { { lo: number, hi: number, decoded: number? } } = {
        { lo = 0, hi = -0x200000, decoded = -9007199254740992 },
        { lo = 1, hi = -0x200000, decoded = -9007199254740991 },
        { lo = 0xFFFFFFFF, hi = 0x1FFFFF, decoded = 9007199254740991 },
        { lo = 0, hi = 0x200000, decoded = 9007199254740992 },
        { lo = 0xFFFFFFFF, hi = -0x200001, decoded = nil },
        { lo = 1, hi = 0x200000, decoded = nil },
    }
    for _, v in ipairs(vectors) do
        buffer.writeu32(raw, 0, v.lo)
        buffer.writei32(raw, 4, v.hi)
        if v.decoded then
            equal(Wire.readFixed(raw, 0), v.decoded)
            Wire.writeFixed(raw, 8, v.decoded)
            equal(buffer.readu32(raw, 8), v.lo)
            equal(buffer.readi32(raw, 12), v.hi)
        else
            equal(pcall(Wire.readFixed, raw, 0), false)
        end
    end
    equal(pcall(Wire.writeFixed, raw, 0, 0 / 0), false)
    equal(pcall(Wire.writeFixed, raw, 0, math.huge), false)
    equal(pcall(Wire.writeFixed, raw, 0, 1 / 2), false)
    Wire.writeFixedVec3(raw, 0, -0.0, -1, 9007199254740992)
    local x, y, z = Wire.readFixedVec3(raw, 0)
    equal(1 / x, math.huge)
    equal(y, -1)
    equal(z, 9007199254740992)

    local maxId = 281474976710655
    Wire.writeHandle(raw, 0, maxId)
    equal(buffer.readu32(raw, 4), 65535)
    buffer.writeu8(raw, 6, 39)
    buffer.writeu8(raw, 7, 231)
    equal(Wire.readHandle(raw, 0), maxId)
    equal(pcall(Wire.writeHandle, raw, 0, maxId + 1), false)
    Wire.writeVec3(raw, 0, vector.create(-3, 8, 5))
    equal(Wire.readVec3(raw, 0), vector.create(-3, 8, 5))
    Wire.writeBool(raw, 0, true)
    equal(buffer.readu8(raw, 0), 1)
    buffer.writeu8(raw, 0, 7)
    equal(Wire.readBool(raw, 0), true)
end

local function strictFrames()
    local host = Test.mockHost()
    local script = register({
        name = "SpecFrame", initial = "Idle", states = { Idle = { enter = function() error("Unexpected spawn") end } },
    })
    host:spawn(42, script)
    host:signal(42, event, 0)
    buffer.writeu16(host.inbound.buf, Wire.FrameSize + Wire.MessageSize + 14, Core.Id.CancelAction)
    equal(pcall(host.step, host), false)
    equal(LF.entity(42), nil)
    host:close()

    local trailing = Test.mockHost()
    Wire.commit(trailing.inbound, 0)
    trailing.inbound.count = 0
    equal(pcall(trailing.step, trailing), false)
    trailing:close()
end

local function cleanupAfterFailedDispatch()
    local host = Test.mockHost({ Core = Core :: any, CoreDeterminism = CoreDeterminism :: any })
    local despawns = 0
    local script = register({
        name = "SpecCleanup", initial = "Idle", states = { Idle = {} },
        onDespawn = function() despawns += 1 end,
    })
    host:despawn(42)
    equal(host.inbound.count, 0)
    host:spawn(41, script)
    host:spawn(42, script)
    host:step()
    host:despawn(41)
    host:step()
    equal(despawns, 1)

    local b, o = host:reserve(CoreDeterminism.Id.DamagedFixed, 42)
    buffer.writeu32(b, o + 8, 1)
    buffer.writei32(b, o + 12, 0x200000) -- Outside the supported fixed-point domain.
    host:despawn(42)
    equal(pcall(host.step, host), false)
    assert(LF.entity(42))
    host:close()
    equal(LF.entity(42), nil)
    equal(despawns, 2)
end

local function stateMachine()
    equal(pcall(HFSM.define, {
        name = "Invalid", initial = "Idle", states = { Idle = {} }, blackboard = { nested = {} },
    }), false)
    local machine = register({
        name = "SpecLca", initial = "Alive",
        blackboard = { trace = 0 },
        states = {
            Alive = {
                initial = "Patrol",
                enter = function(ctx) ctx.bb.trace = 1 end,
                exit = function(ctx) ctx.bb.trace = ctx.bb.trace * 10 + 4 end,
                on = { Perceived = "Dead" } :: HFSM.Handlers,
                children = {
                    Patrol = {
                        on = { Signal = "Alive.Chase" } :: HFSM.Handlers,
                        exit = function(ctx) ctx.bb.trace = ctx.bb.trace * 10 + 2 end,
                    },
                    Chase = { enter = function(ctx) ctx.bb.trace = ctx.bb.trace * 10 + 3 end },
                },
            },
            Dead = { enter = function(ctx) ctx.bb.trace = ctx.bb.trace * 10 + 5 end },
        },
    })
    local function cycle(ctx: Context) HFSM.post(ctx, "Cycle") end
    local looping = register({
        name = "SpecLoop", initial = "First",
        states = {
            First = { enter = cycle, on = { Cycle = "Second" } :: HFSM.Handlers },
            Second = { enter = cycle, on = { Cycle = "First" } :: HFSM.Handlers },
        },
    })
    local host = Test.mockHost()
    host:spawn(1, machine)
    host:spawn(2, machine)
    host:spawn(3, looping)
    host:signal(1, event, 0)
    local b, o = host:reserve(Core.Id.Perceived, 1)
    Wire.writeHandle(b, o, 2)
    LF.DEBUG = true
    host:step()
    LF.DEBUG = false
    equal(host:messages()[1].id, Core.Id.DebugStateChanged)
    equal(bit32.band(buffer.readu16(host.outbound, 6), 4), 4)
    equal(context(1).bb.trace, 12345)
    equal(context(2).bb.trace, 1)
    equal(context(3)._transitionCount, 17)
    equal(context(3)._faulted, true)
    equal(context(1)._faulted, false)
    host:close()
end

local function independentWaits()
    local machine = register({
        name = "SpecWait", initial = "Wait",
        blackboard = function() return { data = {} } end,
        states = {
            Wait = { run = function(ctx)
                local data = ctx.bb.data
                data.payload = Scheduler.waitEvent(ctx, event, 1)
                data.woke = LF.frame()
                Scheduler.waitFrames(ctx, 2)
                data.frame = LF.frame()
                Scheduler.wait(ctx, 2)
                data.seconds = LF.now()
                return nil
            end },
        },
    })
    local host = Test.mockHost()
    host:spawn(1, machine)
    host:spawn(2, machine)
    host:spawn(3, machine)
    host:step()
    host:signal(1, event, 11)
    host:signal(2, event, 22)
    host:step()
    local a, b, time = context(1).bb.data, context(2).bb.data, context(3).bb.data
    assert(a.payload ~= b.payload and a ~= b)
    equal(a.payload.Param, 11)
    equal(b.payload.Param, 22)
    equal(time.payload, nil)
    equal(time.woke, 2)
    host:step()
    equal(a.frame, nil)
    host:step()
    equal(a.frame, 4)
    host:step()
    host:step()
    equal(a.seconds, 6)
    host:close()
end

local function localPostWait()
    local script = register({
        name = "SpecPostedWait", initial = "Wait",
        states = {
            Wait = { run = function(ctx)
                ctx.bb.received = assert(Scheduler.waitEvent(ctx, "Posted")).Value
                return nil
            end },
        },
    })
    local host = Test.mockHost()
    host:spawn(1, script)
    host:step()
    local ctx = context(1)
    HFSM.post(ctx, "Posted", { Value = 42 }, { "Value" })
    host:step()
    host:step()
    equal(ctx.bb.received, 42)
    host:close()
end

local Shape = require("@luauflow/wire_shape")
local PointsProtocol = {
    Module = "GameSkill", SchemaHashLo = 0x2EE9A0EF, SchemaHashHi = 0x2817B82C,
    Id = { ProjectNotice = 0x8000 },
    Meta = {
        [0x8000] = {
            MessageId = 0x8000, Dir = "in", PrefixSize = 7, MinWireSize = 7, MaxWireSize = 7,
            HasAsyncToken = false, TokenOffset = 0, DispatchMode = "-", Extended = false,
            Fields = {
                { Name = "Result", Kind = "u8", Offset = 0, Width = 1 },
                { Name = "Points", Kind = "array", Offset = 1, Width = 6, Count = 3, Stride = 2,
                    Element = { Name = "", Kind = "u16", Offset = 0, Width = 2 } },
            },
        },
    },
}
type ProjectNoticePayload = { Result: number, Points: { number } }

function PointsProtocol.read_ProjectNotice(b: buffer, o: number, payloadSize: number, payload: ProjectNoticePayload): boolean
    return Shape.open(PointsProtocol.Meta[0x8000] :: any, b, o, payloadSize, payload :: any)
end

local function writeNotice(host: Test.MockHost, target: number, first: number): (buffer, number)
    local b, o = host:reserve(PointsProtocol.Id.ProjectNotice, target)
    buffer.writeu8(b, o, result.Succeeded)
    for i = 1, 3 do
        buffer.writeu16(b, o + 1 + (i - 1) * 2, first + i - 1)
    end
    return b, o
end

local function independentArrayWaits()
    local machine = register({
        name = "SpecArrayWait", initial = "Wait",
        states = {
            Wait = { run = function(ctx)
                ctx.bb.first = assert(Scheduler.waitEvent(ctx, "ProjectNotice")).Points
                Scheduler.waitFrames(ctx, 1)
                ctx.bb.second = assert(Scheduler.waitEvent(ctx, "ProjectNotice")).Points
                return nil
            end },
        },
    })
    local host = Test.mockHost({ Core = Core :: any, GameSkill = PointsProtocol :: any })
    host:spawn(1, machine)
    host:spawn(2, machine)
    host:step()
    local raw, first = writeNotice(host, 1, 11)
    local _, second = writeNotice(host, 2, 22)
    local decoded: ProjectNoticePayload = {} :: any
    equal(PointsProtocol.read_ProjectNotice(raw, first, 6, decoded), false)
    equal(decoded.Points, nil)
    assert(PointsProtocol.read_ProjectNotice(raw, first, 7, decoded))
    local array = decoded.Points
    equal(array[1], 11)
    assert(PointsProtocol.read_ProjectNotice(raw, second, 7, decoded))
    equal(decoded.Points, array)
    equal(array[1], 22)
    host:step()
    local a, b = context(1).bb.first, context(2).bb.first
    equal(context(1)._waitWirePayloads[0x8000].Points, a)
    equal(context(2)._waitWirePayloads[0x8000].Points, b)
    assert(a ~= b)
    for i = 1, 3 do
        equal(a[i], 10 + i)
        equal(b[i], 21 + i)
    end
    a[1] = 99
    equal(b[1], 22)
    host:step()
    writeNotice(host, 1, 33)
    writeNotice(host, 2, 44)
    host:step()
    equal(context(1).bb.second, a)
    equal(context(2).bb.second, b)
    for i = 1, 3 do
        equal(a[i], 32 + i)
        equal(b[i], 43 + i)
    end
    host:close()
end

local function emit(ctx: Context, token: number): boolean
    return LF.emitSignal(ctx, token, ctx.hostEpoch)
end

local function runIntent(ctx: Context)
    ctx.bb.result, ctx.bb.token = Scheduler.runAction(ctx, emit, emit)
    return nil
end

local function interrupt(ctx: Context, _payload: Entity.Payload): string
    assert(LF.requestDespawn(ctx, 0))
    return "Idle"
end

local function actionMachine(name: string): number
    return register({
        name = name, initial = "Busy",
        states = {
            Busy = { run = runIntent, on = { Signal = interrupt } :: HFSM.Handlers },
            Idle = {},
        },
    })
end

local function schedulerPoolAndCancel()
    local host = Test.mockHost(nil, 48)
    local script = actionMachine("SpecScheduler")
    host:spawn(1, script)
    host:step()
    equal(context(1).bb.result, result.Failed)
    equal(context(1).bb.token, 0)
    equal(context(1)._wait.kind, nil)
    equal(host.count, 0)
    equal(host.bytes, Wire.FrameSize)
    assert(host.rejects > 0 and Scheduler.idleCount() > 0)

    host.maxBytes = 64
    host:spawn(2, script)
    host:step()
    local ctx = context(2)
    local co = assert(ctx._co)
    local token = ctx._pendingAction.token
    equal(ctx.synced, nil)
    host:actionDone(2, token + 1, 1, result.Succeeded)
    host:actionDone(2, token, 2, result.Succeeded)
    host:step()
    equal(ctx._co, co)
    equal(ctx.bb.result, nil)

    host:actionDone(2, token, 1, result.Succeeded)
    host:step()
    equal(ctx.bb.result, result.Succeeded)
    equal(ctx._co, nil)
    equal(coroutine.status(co), "suspended")
    host:spawn(3, script)
    host:step()
    equal(context(3)._co, co)
    local parked = Scheduler.idleCount()
    host.maxBytes = 48
    host:signal(3, event, 0)
    host:step()
    equal(host:messages()[1].id, Core.Id.RequestDespawn)
    equal(host.count, 1)
    equal(coroutine.status(co), "dead")
    equal(Scheduler.idleCount(), parked)
    host:step()
    local cancel = host:messages()[1]
    equal(cancel.id, Core.Id.CancelAction)
    equal(cancel.target, 3)
    equal(buffer.readu32(cancel.buf, cancel.payload), 1)
    host:step()
    equal(host.count, 0)
    host:close()
end

local function migrationChains()
    local host = Test.mockHost()
    local script = actionMachine("SpecMigration")
    host:spawn(1, script, 65534)
    host:step()
    local ctx = context(1)
    local token = ctx._pendingAction.token
    host:migrate(1, 1, 2, 65534, 65535, token, handoff.Reemit)
    host:actionDone(1, token, 65534, result.Failed)
    host:migrate(1, 2, 3, 65535, 1, token, handoff.ContinueExisting)
    host:actionDone(1, token, 65535, result.Failed)
    host:step()
    equal(host.count, 1)
    local message = host:messages()[1]
    equal(buffer.readi32(message.buf, message.payload + 4), 1)
    equal(ctx.host, 3)
    equal(ctx._wait.hostEpoch, 1)
    equal(ctx._pendingReemitEpoch, 0)
    equal(ctx.bb.result, nil)

    host:migrate(1, 3, 2, 1, 2, token, handoff.ContinueExisting)
    host:migrate(1, 2, 1, 2, 3, token, handoff.ContinueExisting)
    host:actionDone(1, token, 65535, result.Failed)
    host:step()
    equal(ctx.bb.result, nil)
    equal(ctx._wait.continuedMinEpoch, 1)
    equal(host.count, 0)
    host:actionDone(1, token, 1, result.Succeeded)
    host:step()
    equal(ctx.bb.result, result.Succeeded)
    equal(ctx._wait.continuedMinEpoch, 0)

    host:spawn(2, script)
    host:spawn(3, script)
    host:step()
    host.maxBytes = 48
    host:migrate(2, 1, 2, 1, 2, 1, handoff.Reemit)
    host:migrate(3, 1, 2, 1, 2, 1, handoff.Reemit)
    host:migrate(3, 2, 3, 2, 3, 1, handoff.Cancel)
    host:step()
    equal(context(2).bb.result, result.Failed)
    equal(context(3).bb.result, result.Cancelled)
    equal(context(2)._pendingReemitEpoch, 0)
    equal(context(3)._pendingReemitEpoch, 0)
    host:close()
end

local function presentationMirror()
    local host = Test.mockHost({ Core = Core :: any, CorePresentation = CorePresentation :: any }, 32)
    local machine = register({
        name = "SpecMirror", initial = "Idle",
        states = { Idle = { enter = function(ctx) P.setStance(ctx, 7) end } },
    })
    host:spawn(1, machine)
    host:step()
    local ctx = context(1)
    equal(host.count, 0)
    equal(ctx._syncedSentEpoch, 0)
    host.maxBytes = 60
    host:step()
    equal(host.count, 1)
    equal(ctx._syncedSentEpoch, 1)
    host:step()
    equal(host.count, 0)
    host:migrate(1, 1, 2, 1, 2, 0, handoff.ContinueExisting)
    host:step()
    equal(host.count, 1)
    equal(ctx._syncedSentEpoch, 2)

    host.maxBytes = 32
    P.setFlag(ctx, P.Flags.Moving, true)
    P.beginActiveAction(ctx, 10, 21)
    P.endActiveActionByToken(ctx, 9)
    host:step()
    equal(host.count, 0)
    host:migrate(1, 2, 3, 2, 3, 0, handoff.ContinueExisting)
    host:migrate(1, 3, 2, 3, 4, 0, handoff.ContinueExisting)
    host.maxBytes = 60
    host:step()
    local message = host:messages()[1]
    equal(host.count, 1)
    equal(message.id, CorePresentation.Id.SetSyncedState)
    equal(buffer.readu32(message.buf, message.payload), P.Flags.Moving)
    equal(buffer.readu8(message.buf, message.payload + 5), 21)
    equal(ctx._syncedSentEpoch, 4)
    P.endActiveActionByToken(ctx, 10)
    host:step()
    message = host:messages()[1]
    equal(buffer.readu8(message.buf, message.payload + 5), 0)
    equal(buffer.readu8(message.buf, message.payload + 6), 1)
    host:despawn(1)
    host:step()
    equal(host.count, 0)
    host:close()
end

local function fixedMovement()
    local goal = { x = -9007199254740991, y = 0, z = 12 }
    local script = register({
        name = "SpecFixedMove", initial = "Walk",
        states = { Walk = { run = function(ctx)
            ctx.bb.result = A.moveTo(ctx, goal, 300, 17)
            return nil
        end } },
    })
    local host = Test.mockHost({ Core = Core :: any, CoreDeterminism = CoreDeterminism :: any })
    host:spawn(1, script)
    host:step()
    goal.x = 7
    host:migrate(1, 1, 2, 1, 2, 1, handoff.Reemit)
    host:step()
    local message = host:messages()[1]
    equal(message.id, CoreDeterminism.Id.MoveToFixed)
    equal(Wire.readFixed(message.buf, message.payload + 4), -9007199254740991)
    equal(buffer.readu8(message.buf, message.payload + 36), 17)
    host:actionDone(1, 1, 2, result.Succeeded)
    host:step()
    equal(context(1).bb.result, result.Succeeded)
    host:close()
end

local function migrationExit()
    local script = register({
        name = "SpecMigrationExit", initial = "Busy",
        states = {
            Busy = {
                run = runIntent,
                on = { HostMigrated = function(_ctx: Context, ev: Entity.Payload): string?
                    return if ev.NewEpoch == 3 then "Idle" else nil
                end } :: HFSM.Handlers,
            },
            Idle = {},
        },
    })
    local host = Test.mockHost()
    host:spawn(1, script)
    host:step()
    local ctx = context(1)
    host:migrate(1, 1, 2, 1, 2, 1, handoff.Reemit)
    host:migrate(1, 2, 3, 2, 3, 1, handoff.ContinueExisting)
    host:actionDone(1, 1, 1, result.Succeeded)
    host:step()
    equal(ctx.active[1].path, "Idle")
    equal(ctx._pendingReemitEpoch, 0)
    equal(ctx.bb.result, nil)
    equal(host.count, 1)
    equal(host:messages()[1].id, Core.Id.CancelAction)
    host:close()
end

local function migrationPayloadMutation()
    local script = register({
        name = "SpecMigrationMutation", initial = "Busy",
        states = {
            Busy = {
                run = runIntent,
                on = { HostMigrated = function(ctx: Context, ev: Entity.Payload): string?
                    ctx.bb.migrated = true
                    ev.ActiveToken = 0
                    ev.HandoffPolicy = handoff.Cancel
                    ev.PrevHost, ev.NewHost = 99, 99
                    ev.PrevEpoch, ev.NewEpoch = 99, 99
                    return nil
                end } :: HFSM.Handlers,
            },
        },
    })
    local host = Test.mockHost()
    host:spawn(1, script)
    host:step()
    local ctx = context(1)
    local token = ctx._pendingAction.token
    host:migrate(1, 1, 2, 1, 2, token, handoff.Reemit)
    host:actionDone(1, token, 1, result.Failed)
    host:step()
    equal(ctx.bb.migrated, true)
    equal(ctx.bb.result, nil)
    equal(ctx.host, 2)
    equal(ctx._wait.hostEpoch, 2)
    equal(host.count, 1)
    local message = host:messages()[1]
    equal(message.id, Core.Id.EmitSignal)
    equal(buffer.readu32(message.buf, message.payload), token)
    equal(buffer.readi32(message.buf, message.payload + 4), 2)
    host:actionDone(1, token, 2, result.Succeeded)
    host:step()
    equal(ctx.bb.result, result.Succeeded)
    host:close()
end

local function hotReload()
    local replacement = HFSM.define({
        name = "SpecReloadNew", initial = "Root",
        states = {
            Root = {
                initial = "New",
                enter = function(ctx) ctx.bb.rootEnters += 1 end,
                children = { New = { enter = function(ctx, reason) ctx.bb.reason = reason end } },
            },
        },
    })
    local script = register({
        name = "SpecReloadOld", initial = "Root",
        blackboard = { rootEnters = 0 },
        states = {
            Root = {
                initial = "Old",
                enter = function(ctx) ctx.bb.rootEnters += 1 end,
                children = {
                    Old = {
                        run = runIntent,
                        on = { Signal = function(ctx: Context): string?
                            HFSM.remap(ctx, replacement)
                            return nil
                        end } :: HFSM.Handlers,
                    },
                },
            },
        },
    })
    local host = Test.mockHost()
    host:spawn(1, script)
    host:step()
    local ctx = context(1)
    local bb, co = ctx.bb, assert(ctx._co)
    host:signal(1, event, 0)
    host:step()
    equal(ctx.bb, bb)
    equal(ctx.bb.rootEnters, 1)
    equal(ctx.bb.reason, "reload")
    equal(ctx.active[2].path, "Root.New")
    equal(coroutine.status(co), "dead")
    equal(host.count, 1)
    equal(host:messages()[1].id, Core.Id.CancelAction)
    host:close()
end

local cases: { Test.Case } = {
    { name = "Wire boundary vectors", run = wireBoundaries },
    { name = "Frame rejection before dispatch", run = strictFrames },
    { name = "Cleanup of live entities after failed frame dispatch", run = cleanupAfterFailedDispatch },
    { name = "HFSM validation, LCA and transition limit", run = stateMachine },
    { name = "Timers and independent event payloads", run = independentWaits },
    { name = "Local posted events wake matching waiters", run = localPostWait },
    { name = "Same-frame inbound arrays remain private and are reused", run = independentArrayWaits },
    { name = "Action overflow, ghost receipts, pool and cancellation retry", run = schedulerPoolAndCancel },
    { name = "Mixed handoff chains and epoch rollover", run = migrationChains },
    { name = "Presentation baseline, overflow and migration", run = presentationMirror },
    { name = "Fixed movement reemit", run = fixedMovement },
    { name = "State exit revokes pending migration reemit", run = migrationExit },
    { name = "Migration uses the received handoff despite payload mutation", run = migrationPayloadMutation },
    { name = "Reload remaps the active path and preserves the blackboard", run = hotReload },
}

local function installRuntime()
    HFSM.register(runtimeScript, HFSM.define({
        name = "FrameworkRuntime", initial = "Moving",
        states = {
            Moving = {
                run = function(ctx)
                    assert(ctx.handle ~= ctx.id and ctx.hostEpoch == 1)
                    local completed = A.moveTo(ctx, vector.create(3, -5, 7), 16, 2)
                    assert(completed == result.Succeeded and ctx.hostEpoch == 3)
                    assert(P.playAction(ctx, runtimeAction, 1250) == result.Succeeded)
                    assert(LF.emitSignal(ctx, runtimeSignal, ctx.hostEpoch))
                    return nil
                end,
                on = { HostMigrated = function(ctx, ev)
                    assert(ctx.hostEpoch == ev.NewEpoch and ctx.host == ev.NewHost)
                    if ev.NewEpoch == 3 then
                        assert(ctx.handle ~= ctx.id)
                    end
                    return nil
                end } :: HFSM.Handlers,
            },
        },
    }))
    HFSM.register(runtimeRepeat, HFSM.define({
        name = "FrameworkRuntimeRepeat", initial = "Moving",
        states = {
            Moving = { run = function(ctx)
                local moving = false
                while true do
                    assert(A.moveToEntity(ctx, ctx.id, 16, 2) == result.Succeeded)
                    moving = not moving
                    P.setFlag(ctx, P.Flags.Moving, moving)
                end
            end },
        },
    }))
end

return {
    run = function(): number return Test.run(cases) end,
    installRuntime = installRuntime,
}

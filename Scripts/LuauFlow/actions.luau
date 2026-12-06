--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Entity = require("@luauflow/entity")
local Pool = require("@luauflow/pool")
local Scheduler = require("@luauflow/scheduler")
local Schema = require("@luauflow/schema")
local Wire = require("@luauflow/wire")

local Actions = {
    Result = Core.ActionResult,
    wait = Scheduler.wait,
    waitFrames = Scheduler.waitFrames,
    waitEvent = Scheduler.waitEvent,
}

type Context = Entity.EntityContext
type Realtime = typeof(require("@luauflow-gen/CoreRealtime.buffer.gen"))
type Determinism = typeof(require("@luauflow-gen/CoreDeterminism.buffer.gen"))
export type FixedGoal = { x: number, y: number, z: number }
type FixedMove = { x: number, y: number, z: number, speedMode: number }

local fixedMoves: { [number]: FixedMove } = {}
local fixedMovePool = Pool.new(function(): FixedMove
    return { x = 0, y = 0, z = 0, speedMode = 0 }
end, nil)

local function realtime(): Realtime?
    return Schema.protocol("CoreRealtime") :: any
end

local function determinism(): Determinism?
    return Schema.protocol("CoreDeterminism") :: any
end

local function onSpawn(ctx: Context)
    if determinism() then
        fixedMoves[ctx.id] = Pool.acquire(fixedMovePool)
    end
end

local function onDespawn(ctx: Context)
    local move = fixedMoves[ctx.id]
    if move then
        fixedMoves[ctx.id] = nil
        Pool.release(fixedMovePool, move)
    end
end

local function emitMove(ctx: Context, token: number, goal: vector, radius: number, speed: number): boolean
    local protocol = realtime()
    return protocol ~= nil and protocol.write_MoveTo(Wire.out, ctx.id, token, goal, radius, speed)
end

local function emitFixedMove(ctx: Context, token: number, radius: number): boolean
    local protocol, move = determinism(), fixedMoves[ctx.id]
    return protocol ~= nil and move ~= nil
        and protocol.write_MoveToFixed(Wire.out, ctx.id, token, move.x, move.y, move.z, radius, move.speedMode)
end

local function emitMoveToEntity(ctx: Context, token: number, goal: number, radius: number, speed: number): boolean
    local live = realtime()
    if live then
        return live.write_MoveToEntity(Wire.out, ctx.id, token, goal, radius, speed)
    end
    local protocol = determinism()
    return protocol ~= nil and protocol.write_MoveToEntityFixed(Wire.out, ctx.id, token, goal, radius, speed)
end

function Actions.moveToFixed(ctx: Context, x: number, y: number, z: number, radius: number, speedMode: number?): number
    local move = fixedMoves[ctx.id]
    if not move or not Scheduler.canSchedule(ctx) then
        return Core.ActionResult.Failed
    end
    assert(ctx._co == coroutine.running() and ctx._wait.kind == nil, "Move must run in the active state coroutine")
    -- Snapshot fixed coordinates and speed for handoff without allocating a
    -- per-action table or exposing caller-owned mutable data to reemit.
    move.x, move.y, move.z, move.speedMode = x, y, z, speedMode or 0
    local result = Scheduler.runAction(ctx, emitFixedMove, emitFixedMove, radius)
    return result
end

function Actions.moveTo(ctx: Context, goal: vector | FixedGoal, radius: number, speedMode: number?): number
    if type(goal) == "table" then
        return Actions.moveToFixed(ctx, goal.x, goal.y, goal.z, radius, speedMode)
    end
    local result = Scheduler.runAction(ctx, emitMove, emitMove, goal, radius, speedMode or 0)
    return result
end

function Actions.startMove(ctx: Context, goal: vector, radius: number, speedMode: number, onDone: Entity.ActionDoneFn): boolean
    return Scheduler.startAction(ctx, emitMove, emitMove, onDone, goal, radius, speedMode)
end

function Actions.moveToEntity(ctx: Context, goal: number, radius: number, speedMode: number?): number
    local result = Scheduler.runAction(ctx, emitMoveToEntity, emitMoveToEntity, goal, radius, speedMode or 0)
    return result
end

function Actions.stopMove(ctx: Context): boolean
    local live = realtime()
    local action = rawget(ctx, "_pendingAction")
    if live and (not action or action.reemit ~= emitFixedMove) then
        return live.write_StopMove(Wire.out, ctx.id)
    end
    local protocol = determinism()
    return protocol ~= nil and protocol.write_StopMoveFixed(Wire.out, ctx.id)
end

Entity.onSpawn(onSpawn)
Entity.onDespawn(onDespawn)

return Actions

--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Clock = require("@luauflow/clock")
local Debug = require("@luauflow/debug")
local Entity = require("@luauflow/entity")
local Host = require("@luauflow/host")
local Schema = require("@luauflow/schema")
local Wire = require("@luauflow/wire")

local bindings = Host.bindings
local LF = {
    DEBUG = bindings ~= nil and bindings.DEBUG == true,
    query = Host.query,
    det = if bindings then bindings.det else nil,
    actionId = if bindings then bindings.actionId else nil,
    assert = Debug.assert,
}
local standaloneNames: { [string]: number } = {}
local standaloneCount = 0

function LF.entity(id: number): Entity.EntityContext?
    local _, candidate = Host.moduleScope()
    assert(not candidate, "Live entities are unavailable during hot reload initialization")
    return Entity.find(id)
end

function LF.name(name: string): number
    if bindings then
        return bindings.native.internName(name)
    end
    local id = standaloneNames[name]
    if not id then
        standaloneCount += 1
        id = standaloneCount
        standaloneNames[name] = id
    end
    return id
end

function LF.emitSignal(ctx: Entity.EntityContext, name: number, param: number, other: number?): boolean
    return Schema.core().write_EmitSignal(Wire.out, ctx.id, name, param, other or 0)
end

function LF.requestDespawn(ctx: Entity.EntityContext, reason: number): boolean
    return Schema.core().write_RequestDespawn(Wire.out, ctx.id, reason)
end

function LF.now(): number return Clock.now end
function LF.frame(): number return Clock.frame end
function LF.dt(): number return Clock.dt end

function LF.log(ctx: Entity.EntityContext?, level: number, text: number, value: number?): boolean
    return Debug.log(if ctx then ctx.id else 0, level, text, value)
end

Debug.bind(LF)

return LF

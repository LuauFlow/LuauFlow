--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require('@luauflow-gen/Core.buffer.gen')
local HFSM = require('@luauflow/hfsm')
local Entity = require('@luauflow/entity')
local Inbound = require('@luauflow/inbound')
local LF = require('@luauflow/core')
local Step = require('@luauflow/step')

local terminal = LF.name('Terminal')
local filler = LF.name('Filler')
LF.name('Missing')

local function writeTerminal(ctx: Entity.EntityContext, result: number): boolean
    return LF.emitSignal(ctx, terminal, result)
end

local function signal(ctx: Entity.EntityContext, payload: Entity.Payload): string?
    if payload.Param == -1 then error('unhandled entity failure') end
    assert(LF.emitSignal(ctx, filler, 1) and LF.emitSignal(ctx, filler, 2))
    if payload.Param == -2 then error('entity failure after filling outbound') end
    if payload.Param == 1 then
        assert(Step.queueTerminal(ctx, writeTerminal, Core.ActionResult.Succeeded))
        assert(not Step.queueTerminal(ctx, writeTerminal, Core.ActionResult.Cancelled))
    end
    return nil
end

Inbound.registerTerminalFallback(Core.Id.Signal, writeTerminal, Core.ActionResult.Failed)
local handlers: HFSM.Handlers = { Signal = signal }
local states: { [string]: HFSM.State } = { Idle = { on = handlers } }
HFSM.register(LF.name('TerminalAgent'), HFSM.define({name='TerminalAgent', initial='Idle', states=states}))

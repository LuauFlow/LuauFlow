--!strict
-- Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
local Core = require("@luauflow-gen/Core.buffer.gen")
local Host = require("@luauflow/host")
local Schema = require("@luauflow/schema")
local Step = require("@luauflow/step")

local bindings = Host.bindings
local protocols: { Schema.Protocol } = {}

if bindings then
    for _, name in ipairs(bindings.enabledModules) do
        local protocol: Schema.Protocol
        if name == "Core" then
            protocol = Core :: any
        elseif name == "CorePresentation" then
            protocol = require("@luauflow-gen/CorePresentation.buffer.gen") :: any
        elseif name == "CoreRealtime" then
            protocol = require("@luauflow-gen/CoreRealtime.buffer.gen") :: any
        elseif name == "CoreDeterminism" then
            protocol = require("@luauflow-gen/CoreDeterminism.buffer.gen") :: any
        else
            protocol = assert(Schema.registered(name), "No generated protocol registered for " .. name)
        end
        table.insert(protocols, protocol)
    end
else
    protocols[1] = Core :: any
end

local registry = Schema.build(protocols)
Step.configure(registry, if bindings then bindings.native.resolveHandleInfo else nil)

-- Entry modules may cache or re-export boot. Never expose the mutable registry,
-- even through a cached alias. Generated module identities can change at commit,
-- while their validated hashes remain fixed for the lifetime of this VM.
local hashes = Schema.exportedModules()
return table.freeze(setmetatable({ stepLoop = Step.stepLoop, schemaHashes = hashes }, table.freeze({
    __index = function(_, key: string)
        return if key == "modules" then Schema.exportedModules() else nil
    end,
})))

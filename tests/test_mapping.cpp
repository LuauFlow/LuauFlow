// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"

namespace acceptance
{
namespace
{
constexpr std::string_view MapImports = R"lua(
local Core = require("@luauflow-gen/Core.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local id = LF.name("Map")
local function bind(handler, extra)
    HFSM.register(id, HFSM.define({
        name="Map", initial="A", stateNames={"A"},
        states={A={on={Signal=handler},eventNames={"Signal"},onBatch=extra}}
    }))
end
)lua";

std::string MapScript(std::string_view expression = "\"Param\"")
{
    return std::string(MapImports) + "bind(HFSM.map(Core.Id.Signal,Core.Id.EmitSignal,{Name='Name',Other='Other',Param=" +
        std::string(expression) + "}))";
}

void ExpectMap(World& w, Handle h, int expected)
{
    w.Send(h, Core::Signal{w.Vm.GetNameTable().Find("Map"), 23, {}},
        ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 1, 1));
    w.Begin(1);
    auto msg = FrameReader(w.Vm.GetOutboundView()).Next();
    REQUIRE(msg.MessageId == Core::EmitSignal::MessageId);
    REQUIRE(msg.Target.GetEntityId() == h.GetEntityId());
    REQUIRE(Payload<Core::EmitSignal>(msg).Param == expected);
    w.Vm.EndStep();
}
}

void MessageMapDefinition()
{
    World w;
    w.SetEntry(std::string(MapImports) + R"lua(
local fields = {Name="Name", Param=HFSM.subI32("Param", 3), Other="Other"}
local op = HFSM.map(Core.Id.Signal, Core.Id.EmitSignal, fields)
fields.Param = 123
assert(not pcall(function() op.fields.Param = 1 end))
bind(op)
)lua");
    w.Boot();
    const auto h = w.Spawn("Map");
    w.Step();
    ExpectMap(w, h, 20);
}

void MessageMapReference()
{
    for (bool det : {false, true})
    {
        World w;
        if (det) w.EnableDeterministicExecution();
        w.SetEntry(MapScript("HFSM.addI32('Param', 2)"));
        w.Boot();
        const auto h = w.Spawn("Map");
        w.Step();
        ExpectMap(w, h, 25);
    }
    World post;
    post.SetEntry(std::string(MapImports) + R"lua(
local function startup(ctx)
    -- Another protocol may give a different input ID the same script name.
    HFSM.dispatch(ctx, "Signal", {Name=id,Param=0,Other=0}, id, nil, Core.Meta[Core.Id.Perceived])
    HFSM.post(ctx, "Signal", {Name=id,Param=22,Other=0}, {"Name","Param","Other"})
end
local op = HFSM.map(Core.Id.Signal,Core.Id.EmitSignal,{Name="Name",Param=HFSM.addI32("Param", 2),Other="Other"})
HFSM.register(id,HFSM.define({name="Post", initial="A", states={A={enter=startup,on={Signal=op}}}}))
)lua");
    post.Boot();
    post.Spawn("Map");
    post.Begin(1);
    REQUIRE(Payload<Core::EmitSignal>(FrameReader(post.Vm.GetOutboundView()).Next()).Param == 24);
    post.Vm.EndStep();
}

void MessageMapReload()
{
    World w;
    w.SetEntry(MapScript());
    w.Boot();
    const auto h = w.Spawn("Map");
    w.Step();
    ExpectMap(w, h, 23);
    const std::string_view changes[] = {Entry};
    HotReloadResult result;
    w.SetEntry(MapScript("HFSM.addI32('Param', 7)"));
    REQUIRE(w.Vm.HotReload(changes, result) == HotReloadStatus::Ok);
    ExpectMap(w, h, 30);
    w.SetEntry(MapScript("'Name'"));
    REQUIRE(w.Vm.HotReload(changes, result) == HotReloadStatus::Failed);
    ExpectMap(w, h, 30);
}

void MessageMapInvalidSchema()
{
    for (const char* spec : {
        "Core.Id.Signal, Core.Id.EmitSignal, {Name='Name',Other='Other'}",
        "Core.Id.Signal, Core.Id.EmitSignal, {Name='Name',Other='Other',Param='Nope'}",
        "Core.Id.Signal, Core.Id.EmitSignal, {Name='Name',Other=0,Param=2147483648}",
        "Core.Id.Signal, Core.Id.EmitSignal, {Name='Name',Other=0,Param=0,Extra=true}",
        "Core.Id.Signal, Core.Id.EmitSignal, {Name='Name',Other=0,Param='Other'}",
        "Core.Id.Perceived, Core.Id.EmitSignal, {Name=0,Other=0,Param=0}",
        "Core.Id.Signal, Core.Id.CancelAction, {Token=1}",
        "Core.Id.EmitSignal, Core.Id.Signal, {}",
        "Core.Id.ActionDone, Core.Id.EmitSignal, {Name=0,Other=0,Param=0}"})
    {
        World w;
        w.SetEntry(std::string(MapImports) + "bind(HFSM.map(" + spec + "))");
        REQUIRE(!w.Vm.Boot(w.Config));
        REQUIRE(w.Vm.GetState() == RuntimeState::Faulted);
    }
    World forged;
    forged.SetEntry(std::string(MapImports) + R"lua(
local bad = table.clone(HFSM.addI32("Param", 1))
bad.operand = "not an integer"
bind(HFSM.map(Core.Id.Signal, Core.Id.EmitSignal, {Name="Name", Other=0, Param=table.freeze(bad)}))
)lua");
    REQUIRE(!forged.Vm.Boot(forged.Config));
    World conflict;
    conflict.SetEntry(std::string(MapImports) + R"lua(
bind(HFSM.map(Core.Id.Signal,Core.Id.EmitSignal,{Name="Name",Other="Other",Param=1}), {Signal=function() end})
)lua");
    REQUIRE(!conflict.Vm.Boot(conflict.Config));
}
}

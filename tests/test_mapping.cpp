// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#include "fixtures/generated/BatchTypes.buffer.gen.hpp"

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

void FrameworkDriverCompatibility()
{
    for (const char* replacement : {"driverVersion = 703", "previous = 1", "return {}", "return {driverVersion = 703}"})
    {
        World w;
        auto& source = w.Vfs.Scripts.at("@luauflow/inbound.luau");
        constexpr std::string_view original = "driverVersion = 704";
        if (std::string_view(replacement).starts_with("return"))
            source = replacement; // An older module has no script-side version guard.
        else
            source.replace(source.find(original), original.size(), replacement);
        w.SetEntry(MapScript());
        REQUIRE(!w.Vm.Boot(w.Config));
        REQUIRE(w.Vm.GetState() == RuntimeState::Faulted);
        REQUIRE(w.Vfs.Log.find("framework driver mismatch") != std::string::npos);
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
        REQUIRE(w.Vm.GetStats().NativeMappedRows == (det ? 0u : 1u));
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

    World deferred;
    deferred.SetEntry(std::string(MapImports) + "bind(function() end)");
    deferred.Boot();
    const auto actor = deferred.Spawn("Map");
    deferred.Step();
    deferred.SetEntry(MapScript());
    REQUIRE(deferred.Vm.HotReload(changes, result) == HotReloadStatus::Ok);
    ExpectMap(deferred, actor, 23);
    REQUIRE(deferred.Vm.GetStats().NativeMappedRows == 1);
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

namespace
{
void MappedRoundTrip(bool transform)
{
    World w;
    w.Config.InitialInboundBytes = w.Config.InitialOutboundBytes = 32;
    w.Config.MaxBufferBytes = 512 * 1024;
    w.SetEntry(MapScript(transform ? "HFSM.addI32('Param', 1)" : "'Param'"));
    w.Boot();
    const auto h = w.Spawn("Map"), other = w.Spawn("Map");
    w.Step();
    const auto name = w.Vm.GetNameTable().Find("Map");
    constexpr int count = 10000;
    for (int i = 0; i < count; ++i) w.Send(h, Core::Signal{name, -i, other});
    w.Begin(count);
    FrameReader out(w.Vm.GetOutboundView());
    for (int i = 0; i < count; ++i)
    {
        const auto msg = out.Next();
        const auto p = Payload<Core::EmitSignal>(msg);
        REQUIRE(msg.Target.Raw == h.GetEntityId() && p.Name == name && p.Param == -i + (transform ? 1 : 0));
        REQUIRE(WireLoad<Handle>(msg.Payload + offsetof(Core::EmitSignal, Other)).Raw == other.GetEntityId());
    }
    out.ExpectEnd();
    REQUIRE(w.Vm.GetStats().NativeMappedRows == count);
    REQUIRE(!w.Vm.GetStats().OverflowCount && !w.Vm.GetStats().GhostDrops);
    w.Vm.EndStep();
}
}

void BufferMappedRoundtrip10K() { MappedRoundTrip(false); }
void BufferMappedTransform10K() { MappedRoundTrip(true); }

void MessageMapDifferentLayouts()
{
    World w;
    gen::BatchTypes::RegisterSchema(w.Vm.GetSchemaRegistry());
    w.Vfs.Scripts["@acceptance/BatchTypes.buffer.gen.luau"] =
        ReadTextFile(std::filesystem::path(__FILE__).parent_path() / "fixtures/generated/BatchTypes.buffer.gen.luau");
    w.Vfs.Scripts[std::string(Entry)] = R"lua(
local P = require("@acceptance/BatchTypes.buffer.gen")
require("@luauflow/schema").register(P)
local boot = require("@luauflow/boot")
)lua" + std::string(MapImports) + R"lua(
bind(HFSM.map(Core.Id.Signal, P.Id.ReorderedOut, {Key=42, Entity="Other", Amount=-12345}))
return boot
)lua";
    w.Boot();
    const auto h = w.Spawn("Map"), other = w.Spawn("Map");
    w.Step();
    for (int i = 0; i < 12; ++i) w.Send(h, Core::Signal{1,i,other});
    w.Begin(12);
    FrameReader out(w.Vm.GetOutboundView());
    for (int i = 0; i < 12; ++i)
    {
        const auto row = out.Next();
        REQUIRE(row.Target.Raw == h.GetEntityId());
        const auto p = Payload<gen::BatchTypes::ReorderedOut>(row);
        REQUIRE(p.Key == 42 && WireLoad<std::int64_t>(row.Payload + 8) == -12345);
        REQUIRE(WireLoad<Handle>(row.Payload).Raw == other.GetEntityId());
    }
    out.ExpectEnd();
    REQUIRE(w.Vm.GetStats().NativeMappedRows == 12);
    w.Vm.EndStep();

    World flags;
    gen::BatchTypes::RegisterSchema(flags.Vm.GetSchemaRegistry());
    flags.Vfs.Scripts = w.Vfs.Scripts;
    flags.Vfs.Scripts[std::string(Entry)] = R"lua(
local P = require("@acceptance/BatchTypes.buffer.gen")
require("@luauflow/schema").register(P)
local boot = require("@luauflow/boot")
)lua" + std::string(MapImports) + R"lua(
local op = HFSM.map(Core.Id.Perceived,P.Id.FlagOut,{Active="Gained",Source="Other"})
HFSM.register(id, HFSM.define({name="Map",initial="A",states={A={on={Perceived=op}}}}))
-- A wide generated writer expects one table and must not receive 65 positional arguments.
local Mapping = require("@luauflow/mapping_compiler")
local fields, desc = {}, {}
for i=1,65 do
    local key = "Field" .. tostring(i)
    fields[key] = i
    desc[i] = {Name=key,Kind="i32"}
end
local function wide(_, target, values, ...)
    assert(target==1 and select("#",...)==0)
    for i=1,65 do assert(values[desc[i].Name]==i) end
    return true
end
local plan = Mapping.compile(HFSM.map(1,2,fields),"Wide", {
    {name="Wide", meta={Dir="in"},fn=wide}, {name="Out", meta={Dir="out",Fields=desc},fn=wide}
})
plan.run(1,{})
return boot
)lua";
    flags.Boot();
    const auto actor = flags.Spawn("Map");
    flags.Step();
    for (std::uint8_t value : std::array<std::uint8_t,3>{0,2,255})
        flags.Send(actor, Core::Perceived{actor,1,value});
    flags.Begin(3);
    FrameReader events(flags.Vm.GetOutboundView());
    for (int v : {0,1,1})
    {
        const auto row = events.Next();
        REQUIRE(Payload<gen::BatchTypes::FlagOut>(row).Active == v);
        REQUIRE(WireLoad<Handle>(row.Payload+1).Raw == actor.GetEntityId());
    }
    events.ExpectEnd();
    flags.Vm.EndStep();
    REQUIRE(flags.Vm.GetStats().NativeMappedRows == 3);

    World small;
    gen::BatchTypes::RegisterSchema(small.Vm.GetSchemaRegistry());
    small.Vfs.Scripts = w.Vfs.Scripts;
    small.Config.InitialInboundBytes = small.Config.InitialOutboundBytes = 32;
    small.Config.MaxBufferBytes = 118; // three 28-byte input rows fit, only two 30-byte output rows fit
    small.Boot();
    const auto x = small.Spawn("Map");
    small.Step();
    const auto y = small.Spawn("Map");
    small.Step();
    for (int i = 0; i < 3; ++i) small.Send(x, Core::Signal{1,i,y});
    small.Step(2);
    REQUIRE(small.Vm.GetStats().NativeMappedRows == 2 && small.Vm.GetStats().OverflowCount == 1);
    small.Send(y, Core::Signal{1,22,{}});
    small.Step(1);
}

void MessageMapSingleRow()
{
    for (bool customReader : {true, false})
    {
        World w;
        if (customReader)
        {
            auto& code = w.Vfs.Scripts.at("@luauflow-gen/Core.buffer.gen.luau");
            code.insert(code.find("return table.freeze(M)"), R"lua(
local read = M.read_Signal
M.read_Signal = function(b,o,s,p,checked)
    local ok = read(b,o,s,p,checked)
    p.Param += 100
    return ok
end
)lua");
        }
        w.SetEntry(MapScript("HFSM.subI32('Param', -1)"));
        w.Boot();
        const auto h = w.Spawn("Map");
        w.Step();
        ExpectMap(w, h, customReader ? 124 : 24);
        REQUIRE(w.Vm.GetStats().NativeMappedRows == (customReader ? 0u : 1u));
    }
}

void MessageMapMixedDispatch()
{
    World w;
    w.SetEntry(std::string(MapImports) + R"lua(
local Scheduler = require("@luauflow/scheduler")
local function wait(ctx)
    if ctx.spawnFlags == 1 then
        local p = Scheduler.waitEvent(ctx, "Signal")
        assert(LF.emitSignal(ctx,id,p.Param + 100,0))
    end
end
local op = HFSM.map(Core.Id.Signal, Core.Id.EmitSignal, {Name="Name", Param="Param", Other="Other"})
HFSM.register(id, HFSM.define({
    name="Map", initial="Parent", stateNames={"Parent","Row"}, states={
        Parent={initial="Child", childNames={"Child"}, children={Child={run=wait}},
            on={Signal=op,Perceived="Row"},eventNames={"Signal","Perceived"}},
        Row={on={Signal=function(ctx,p) assert(LF.emitSignal(ctx,id,-p.Param,0)) end},eventNames={"Signal"}}
    }
}))
)lua");
    w.Boot();
    const auto a = w.Spawn("Map"), b = w.Spawn("Map"), waiter = w.Spawn("Map",1);
    w.Step();
    w.Signal(a,"Map",1);
    w.Signal(b,"Map",2);
    w.Send(a, Core::Perceived{b,1,1});
    w.Signal(a,"Map",3);
    w.Signal(b,"Map",4);
    w.Signal(waiter,"Map",5);
    w.Begin(6);
    FrameReader out(w.Vm.GetOutboundView());
    for (const auto expected : {1,2,-3,4,5,105})
        REQUIRE(Payload<Core::EmitSignal>(out.Next()).Param == expected);
    out.ExpectEnd();
    w.Vm.EndStep();
    REQUIRE(w.Vm.GetStats().NativeMappedRows == 3);
    ExpectMap(w, waiter, 23);
    REQUIRE(w.Vm.GetStats().NativeMappedRows == 4);
}

void MessageMapPartialFailure()
{
    World w;
    w.SetEntry(MapScript("HFSM.addI32('Param',1)"));
    w.Boot();
    const auto broken = w.Spawn("Map"), good = w.Spawn("Map");
    w.Step();
    for (const auto v : {1,2,INT32_MAX,4}) w.Signal(broken,"Map",v);
    w.Signal(good,"Map",8);
    w.Begin(3);
    FrameReader out(w.Vm.GetOutboundView());
    for (int v : {2,3,9}) REQUIRE(Payload<Core::EmitSignal>(out.Next()).Param == v);
    out.ExpectEnd();
    w.Vm.EndStep();
    REQUIRE(w.Vm.GetStats().NativeMappedRows == 3);
    const std::uint64_t ids[] = {broken.GetEntityId(),good.GetEntityId()};
    std::vector<EntityDebugSnapshot> snaps;
    REQUIRE(w.Vm.GetEntityDebugSnapshots(ids, snaps) && snaps.size() == 2 && snaps[0].Faulted && !snaps[1].Faulted);
    ExpectMap(w, good, 24);
}

void MessageMapPolicy()
{
    for (bool limited : {false, true})
    {
        World w;
        RuntimePolicy policy;
        const std::uint16_t allowed[] = {Core::RequestDespawn::MessageId};
        policy.RestrictIntents = !limited;
        if (limited) policy.Limits.MaxOutboundMessagesPerStep = 1;
        else policy.Intents = allowed;
        REQUIRE(w.Vm.SetPolicy(policy));
        w.SetEntry(MapScript());
        w.Boot();
        const auto h = w.Spawn("Map");
        w.Step();
        w.Signal(h,"Map",1);
        w.Signal(h,"Map",2);
        if (limited)
        {
            REQUIRE(w.Vm.BeginStep(w.LogicDt,2).Status == StepStatus::Faulted);
            REQUIRE(w.Vm.GetFaultInfo().Limit == Resource::Outbound);
        }
        else
        {
            w.Step();
            REQUIRE(w.Vm.GetStats().NativeMappedRows == 2);
        }
    }
    World ghost;
    ghost.SetEntry(MapScript());
    ghost.Boot();
    const auto h = ghost.Spawn("Map"), stale = ghost.Spawn("Map");
    ghost.Step();
    REQUIRE(ghost.Vm.DestroyEntity(stale, 0));
    ghost.Step();
    ghost.Send(h, Core::Signal{1,2,stale});
    ghost.Step(1);
    REQUIRE(ghost.Vm.GetStats().GhostDrops == 1);
}

void MessageMapIsolation()
{
    World a,b;
    a.SetEntry(MapScript());
    b.SetEntry(MapScript("HFSM.addI32('Param',17)"));
    a.Boot();
    b.Boot();
    const auto first = a.Spawn("Map"), second = b.Spawn("Map");
    REQUIRE(first == second);
    a.Step();
    b.Step();
    ExpectMap(a, first, 23);
    ExpectMap(b, second, 40);
    const auto previous = a.Vm.GetRuntimeId();
    REQUIRE(a.Vm.Reboot());
    REQUIRE(a.Vm.GetRuntimeId() != previous && a.Vm.GetStats().NativeMappedRows == 0);
    a.Frame = 0;
    const auto after = a.Spawn("Map");
    a.Step();
    ExpectMap(a, after, 23);
    ExpectMap(b, second, 40);
    REQUIRE(a.Vm.GetStats().NativeMappedRows == 1 && b.Vm.GetStats().NativeMappedRows == 2);
}
}

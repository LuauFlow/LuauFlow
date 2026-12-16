// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"

namespace acceptance
{
namespace
{
void EntityTerminalDelivery()
{
    World world;
    constexpr auto capacity = sizeof(FrameHeader) + 2 * (sizeof(MessageHeader) + Core::EmitSignal::WireSize);
    world.Config.InitialInboundBytes = world.Config.InitialOutboundBytes = world.Config.MaxBufferBytes = capacity;
    world.SetFixture("terminals.luau");
    world.Boot();

    const auto expect = [&](Handle entity, Result result, int writerOffset = 0) {
        world.Begin(1);
        FrameReader reader(world.Vm.GetOutboundView());
        const auto message = reader.Next();
        REQUIRE(message.Target.GetEntityId() == entity.GetEntityId());
        const auto signal = Payload<Core::EmitSignal>(message);
        REQUIRE(signal.Name == world.Vm.GetNameTable().Find("Terminal"));
        REQUIRE(signal.Param == static_cast<int>(result) + writerOffset);
        reader.ExpectEnd();
        world.Vm.EndStep();
    };

    auto& source = world.Vfs.Scripts.at(std::string(Entry));
    const auto registration = source.find("Inbound.registerTerminalFallback");
    REQUIRE(registration != std::string::npos);
    source.insert(registration, R"lua(
local function writeReloadedFallback(ctx: Entity.EntityContext, result: number): boolean
    return LF.emitSignal(ctx, terminal, result + 100)
end
)lua");
    constexpr std::string_view oldWriter = "Core.Id.Signal, writeTerminal,";
    const auto writer = source.find(oldWriter, registration);
    REQUIRE(writer != std::string::npos);
    source.replace(writer, oldWriter.size(), "Core.Id.Signal, writeReloadedFallback,");
    HotReloadResult reload;
    const auto validSource = source;
    source.insert(source.rfind("return boot"), "error('reject after registering a new fallback')\n");
    REQUIRE(world.Vm.HotReload({&Entry, 1}, reload) == HotReloadStatus::Failed);
    const auto beforeCommit = world.Spawn("TerminalAgent");
    world.Signal(beforeCommit, "Terminal", -1);
    expect(beforeCommit, Result::Failed);

    const auto pending = world.Spawn("TerminalAgent");
    world.Signal(pending, "Terminal", -2);
    world.Step(2); // Filler commands consume the entire outbound frame.
    source = validSource;
    REQUIRE(world.Vm.HotReload({&Entry, 1}, reload) == HotReloadStatus::Ok);
    expect(pending, Result::Failed);

    const auto normal = world.Spawn("TerminalAgent");
    world.Signal(normal, "Terminal", 1);
    world.Step(2);
    expect(normal, Result::Succeeded);
    world.Step();

    const auto missing = world.Spawn("Missing");
    world.Signal(missing, "Terminal");
    expect(missing, Result::Failed, 100);
    const auto faulted = world.Spawn("TerminalAgent");
    world.Signal(faulted, "Terminal", -1);
    expect(faulted, Result::Failed, 100);

    const auto removed = world.Spawn("TerminalAgent");
    world.Signal(removed, "Terminal", 1);
    world.Step(2);
    REQUIRE(world.Vm.DestroyEntity(removed, 0));
    world.Step();

    const auto reused = world.Spawn("TerminalAgent");
    world.Signal(reused, "Terminal", 1);
    world.Step(2);
    for (int attempt = 2; attempt < 8; ++attempt)
    {
        world.Signal(reused, "Terminal");
        world.Step(2);
    }
    world.Signal(reused, "Terminal");
    REQUIRE(world.Vm.BeginStep(world.LogicDt, ++world.Frame).Status == StepStatus::Faulted);
    REQUIRE(world.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(world.Vfs.Log.find("Entity terminal could not be delivered") != std::string::npos);
}

void ReloadPostStepAndIndirectImports()
{
    World world;
    auto& sources = world.Vfs.Scripts;
    constexpr std::string_view entry = R"lua(
local HFSM = require('@luauflow/hfsm')
local LF = require('@luauflow/core')
HFSM.register(LF.name('Agent'), require('./agent'))
)lua";
    world.SetEntry(entry);
    sources["@acceptance/helper.luau"] = R"lua(
local LF = require('@luauflow/core')
local Step = require('@luauflow/step')
local ping = LF.name('Ping')
local pending
Step.onPostStep(function()
    if pending then LF.emitSignal(pending, ping, 100); pending = nil end
end)
return {
    report = function(ctx) pending = ctx end,
    configure = function() return require('./data') end,
    registerHook = Step.onPostStep,
}
)lua";
    const auto setAgent = [&](std::string_view config, bool registerHook = true) {
        sources["@acceptance/agent.luau"] = R"lua(
local HFSM = require('@luauflow/hfsm')
local LF = require('@luauflow/core')
local H = require('./helper')
local ping = LF.name('Ping')
local config = )lua" + std::string(config) + R"lua(
local queued
local function queue(ctx) queued = ctx end
local function flush()
    if queued then LF.emitSignal(queued, ping, config.value) end
end
)lua" + (registerHook ? "H.registerHook(flush)\n" : "") + R"lua(
return HFSM.define({name='Agent', initial='Active', states={
    Active={enter=queue, on={Signal=function(ctx) H.report(ctx); queue(ctx) end}},
}})
)lua";
    };
    sources["@acceptance/data.luau"] = "return {value=1}";
    setAgent("require('./data')");
    world.Boot();
    const auto agent = world.Spawn("Agent");
    world.Step(1);
    const auto expectHooks = [&](int value) {
        world.Signal(agent, "Ping");
        world.Begin(value ? 2 : 1);
        FrameReader reader(world.Vm.GetOutboundView());
        REQUIRE(Payload<Core::EmitSignal>(reader.Next()).Param == 100);
        if (value)
            REQUIRE(Payload<Core::EmitSignal>(reader.Next()).Param == value);
        reader.ExpectEnd();
        world.Vm.EndStep();
    };
    expectHooks(1);

    const std::string_view changed[] = {"@acceptance/./data.luau"};
    HotReloadResult result;
    setAgent("H.configure()");
    sources["@acceptance/data.luau"] = "return {value=2}";
    world.SetEntry(std::string(entry) + "error('reject after registering candidate hooks')");
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Failed);
    expectHooks(1);

    world.SetEntry(entry);
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Ok);
    const std::vector<std::string> expected{"@acceptance/data", "@acceptance/agent", "@acceptance/entry"};
    REQUIRE(result.ReloadedModules == expected);
    expectHooks(2);

    // The helper stayed live. The agent must still depend on the data it read via the helper.
    sources["@acceptance/data.luau"] = "return {value=3}";
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Ok);
    REQUIRE(result.ReloadedModules == expected);
    expectHooks(3);

    setAgent("H.configure()", false);
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Ok);
    expectHooks(0);
}

void ReloadProtocolBindings()
{
    World world(true);
    Realtime::RegisterSchema(world.Vm.GetSchemaRegistry());
    world.SetEntry(R"lua(
local Actions = require('@luauflow/actions')
local HFSM = require('@luauflow/hfsm')
local LF = require('@luauflow/core')
local Schema = require('@luauflow/schema')
local ping = LF.name('Ping')
local function completed() end
local function signal(ctx, payload)
    assert(Schema.protocol('Core') == require('@luauflow-gen/Core.buffer.gen'))
    assert(Schema.protocol('CoreRealtime') == require('@luauflow-gen/CoreRealtime.buffer.gen'))
    assert(LF.emitSignal(ctx, ping, payload.Param))
    assert(Actions.startMove(ctx, vector.create(1, 2, 3), 0, 1, completed))
end
HFSM.register(LF.name('Agent'), HFSM.define({name='Agent', initial='Idle', states={Idle={on={Signal=signal}}}}))
)lua");
    world.Boot();
    const auto agent = world.Spawn("Agent");
    world.Step();
    const auto expectBindings = [&](int value, int speedMode) {
        world.Signal(agent, "Ping", 7);
        world.Begin(2);
        FrameReader reader(world.Vm.GetOutboundView());
        REQUIRE(Payload<Core::EmitSignal>(reader.Next()).Param == value);
        REQUIRE(Payload<Realtime::MoveTo>(reader.Next()).SpeedMode == speedMode);
        const auto ticket = world.Acquire(1);
        reader.ExpectEnd();
        world.Vm.EndStep();
        world.Complete(ticket);
        world.Step();
    };
    expectBindings(7, 1);

    constexpr std::string_view core = "@luauflow-gen/Core.buffer.gen.luau";
    constexpr std::string_view realtime = "@luauflow-gen/CoreRealtime.buffer.gen.luau";
    const auto amend = [&](std::string_view path, std::string_view code) {
        auto& source = world.Vfs.Scripts.at(std::string(path));
        const auto offset = source.rfind("return table.freeze(M)");
        REQUIRE(offset != std::string::npos);
        source.insert(offset, code);
    };
    amend(core, R"lua(
local read = M.read_Signal
function M.read_Signal(b, o, size, out)
    if not read(b, o, size, out) then return false end
    out.Param += 10
    return true
end
local write = M.write_EmitSignal
function M.write_EmitSignal(w, target, name, param, other)
    return write(w, target, name, param + 100, other)
end
)lua");
    amend(realtime, R"lua(
local write = M.write_MoveTo
function M.write_MoveTo(w, target, token, goal, radius, speed)
    return write(w, target, token, goal, radius, speed + 2)
end
)lua");
    const std::string_view changed[] = {core, realtime};
    HotReloadResult result;
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Ok);
    expectBindings(117, 3);

    auto& candidate = world.Vfs.Scripts.at(std::string(core));
    const auto original = candidate;
    amend(core, "M.write_EmitSignal = nil\nsetmetatable(M, {__index=function() error('missing writer') end})\n");
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Failed);
    REQUIRE(result.ReloadedModules.empty());
    expectBindings(117, 3);
    candidate = original;
    amend(core, "M.read_Signal = nil\n");
    amend(realtime, "M.write_MoveTo = function() error('uncommitted writer') end\n");
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Failed);
    REQUIRE(result.ReloadedModules.empty() && result.Diagnostics.back().find("Missing inbound reader: Signal") != std::string::npos);
    expectBindings(117, 3);
}

void DeterministicDebugOutput()
{
    const auto run = [](bool enableDebug) {
        World world;
        world.EnableDeterministicExecution();
        constexpr auto capacity = sizeof(FrameHeader) + sizeof(MessageHeader) + Core::EmitSignal::WireSize;
        world.Config.InitialInboundBytes = world.Config.InitialOutboundBytes = world.Config.MaxBufferBytes = capacity;
        world.SetEntry(R"lua(
local Debug = require('@luauflow/debug')
local HFSM = require('@luauflow/hfsm')
local LF = require('@luauflow/core')
local ping = LF.name('Ping')
local function signal(ctx)
    assert(not LF.DEBUG)
    Debug.stateChanged(ctx.id, ping, ping, ping)
    assert(LF.emitSignal(ctx, ping, 42))
end
HFSM.register(LF.name('Agent'), HFSM.define({name='Agent', initial='Idle',
    stateNames={'Idle'}, states={Idle={eventNames={'Signal'}, on={Signal=signal}}}}))
)lua");
        world.Boot();
        const auto agent = world.Spawn("Agent");
        world.Step();
        REQUIRE(world.Vm.SetDebugOutputEnabled(enableDebug) == !enableDebug);
        world.Send(agent, Core::Signal{world.Vm.GetNameTable().Find("Ping"), 0, {}},
            ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 1, 1));
        world.Begin(1);
        FrameReader reader(world.Vm.GetOutboundView());
        REQUIRE(Payload<Core::EmitSignal>(reader.Next()).Param == 42);
        reader.ExpectEnd();
        world.Vm.EndStep();
        return world.Vm.GetLastFrameHash();
    };
    const auto baseline = run(false);
    REQUIRE(baseline != 0 && baseline == run(true));
}
}

void HotReloadAtomicTransaction()
{
    World world;
    unsigned reloadEntries = 0;
    RuntimePolicy policy;
    policy.UserData = &reloadEntries;
    policy.CheckModule = [](void* user, const ModuleAccessContext& ctx) -> std::int32_t {
        if (std::string_view(ctx.RequestedModule) != "@acceptance/entry") return 1;
        if (ctx.IsHotReload && ctx.IsEntryModule) ++*static_cast<unsigned*>(user);
        return 1;
    };
    REQUIRE(world.Vm.SetPolicy(policy));
    auto& sources = world.Vfs.Scripts;
    world.SetEntry(R"lua(
local HFSM = require('@luauflow/hfsm')
local LF = require('@luauflow/core')
local stable = require('./stable')
local alias = require('./bootstrap')
HFSM.register(LF.name('Reloadable'), require('./machine'))
HFSM.register(LF.name('SameLeaf'), require('./sameLeaf'))
HFSM.register(LF.name('Unaffected'), HFSM.define({name='Other', initial='Other', states={Other={run=stable.run}}}))
)lua");
    sources["@acceptance/bootstrap.luau"] = "return require('@luauflow/boot')";
    sources["@acceptance/stable.luau"] = R"lua(
local Scheduler = require('@luauflow/scheduler')
local Wire = require('@luauflow/wire')
local P = require('@luauflow-gen/CorePresentation.buffer.gen')
local function emit(ctx, token)
    return P.write_PlayAction(Wire.out, ctx.id, token, 1, 1000)
end
return {run=function(ctx) Scheduler.runAction(ctx, emit, emit); return nil end}
)lua";
    Presentation::RegisterSchema(world.Vm.GetSchemaRegistry());
    LoadFrameworkScripts(world.Vfs, true);
    const auto setVersion = [&](std::string_view leaf, int value) {
        sources["@acceptance/a.luau"] = "return {leaf='" + std::string(leaf) + "', value=" + std::to_string(value) + "}";
    };
    setVersion("Old", 2);
    sources["@acceptance/machine.luau"] = R"lua(
local HFSM = require('@luauflow/hfsm')
local LF = require('@luauflow/core')
local Config = require('./a')
local stable = require('./stable')
local ping = LF.name('ReloadPing')
local function signal(ctx)
    LF.emitSignal(ctx, ping, ctx.bb.value + Config.value)
end
local child = {on={Signal=signal}, run=stable.run}
return HFSM.define({name='Machine', initial='Other', states={
    Other={on={Signal='Root'}}, Root={initial=Config.leaf, children={[Config.leaf]=child}},
}, blackboard={value=40}})
)lua";
    sources["@acceptance/sameLeaf.luau"] = R"lua(
local HFSM = require('@luauflow/hfsm')
local stable = require('./stable')
local config = require('./a')
return HFSM.define({name='Same', initial='Same', states={Same={run=stable.run, on={Signal=function(ctx)
    ctx.bb.value = config.value
end}}}})
)lua";
    world.Boot();
    const auto target = world.Spawn("Reloadable");
    const auto unaffected = world.Spawn("Unaffected");
    const auto sameLeaf = world.Spawn("SameLeaf");
    world.Step(2);
    world.Signal(target, "ReloadPing");
    world.Begin(1);
    const auto moving = world.Acquire();
    world.Vm.EndStep();

    HotReloadResult result;
    const std::string_view changed[] = {"@acceptance/./a.luau"};
    const auto expectOld = [&](int value, const char* path) {
        world.Signal(target, "ReloadPing");
        world.Begin(1);
        FrameReader reader(world.Vm.GetOutboundView());
        REQUIRE(Payload<Core::EmitSignal>(reader.Next()).Param == value);
        reader.ExpectEnd();
        const std::uint64_t ids[] = {target.GetEntityId(), unaffected.GetEntityId(), sameLeaf.GetEntityId()};
        std::vector<EntityDebugSnapshot> snapshots;
        REQUIRE(world.Vm.GetEntityDebugSnapshots(ids, snapshots) && snapshots.size() == 3);
        REQUIRE(world.Vm.GetNameTable().GetName(snapshots[0].ActivePath) == path);
        REQUIRE(snapshots[0].HostEpoch == 1 && snapshots[1].ActionToken == 1 && snapshots[2].ActionToken == 1);
        world.Vm.EndStep();
    };
    auto& entryCode = sources.at(std::string(Entry));
    const auto original = entryCode;
    const auto prefix = original.substr(0, original.rfind("return boot")) + "LF.name('CandidateOnly')\n";
    for (auto invalid : {"return 42", "return {}", "return {stepLoop=boot.stepLoop}",
        "return {schemaHashes=boot.schemaHashes}",
        "return {schemaHashes={Core={SchemaHashLo=0, SchemaHashHi=0}},stepLoop=boot.stepLoop}"})
    {
        entryCode = prefix + invalid;
        REQUIRE(world.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Failed);
        REQUIRE(result.ReloadedModules.empty() && !result.MigratedEntities && !result.Diagnostics.empty());
        REQUIRE(!world.Vm.GetNameTable().Find("CandidateOnly"));
        expectOld(42, "Root.Old");
    }
    entryCode = prefix + "return {schemaHashes=boot.schemaHashes,stepLoop=function() error('unused') end}";
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::RestartRequired);
    REQUIRE(reloadEntries == 6 && result.ReloadedModules.empty() && !result.MigratedEntities);
    REQUIRE(!world.Vm.GetNameTable().Find("CandidateOnly"));
    expectOld(42, "Root.Old");
    entryCode = prefix + "assert(boot.modules == boot.schemaHashes) boot.schemaHashes.Core=nil return boot";
    REQUIRE(world.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Failed);
    expectOld(42, "Root.Old");
    entryCode = prefix + "alias.schemaHashes.Core = nil return alias";
    REQUIRE(world.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Failed);
    entryCode = prefix + "alias.modules.Core = nil return alias";
    REQUIRE(world.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Failed);
    entryCode = original;
    REQUIRE(world.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Ok);
    expectOld(42, "Root.Old");
    sources["@acceptance/a.luau"] = "\nlocal =";
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Failed);
    REQUIRE(result.ReloadedModules.empty() && result.Diagnostics.back().find(":2:") != std::string::npos);
    expectOld(42, "Root.Old");
    sources["@acceptance/a.luau"] = "require('@luauflow/core').name('TempNew'); return {leaf='Old', value=999}";
    const auto good = sources["@acceptance/machine.luau"];
    sources["@acceptance/machine.luau"] = "local a = require('./a')\nerror('candidate failure')";
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Failed);
    REQUIRE(result.ReloadedModules.empty() && result.Diagnostics.back().find("machine:2: candidate failure") != std::string::npos);
    REQUIRE(world.Vm.GetNameTable().Find("TempNew") == 0);
    expectOld(42, "Root.Old");

    sources["@acceptance/machine.luau"] = R"lua(
local HFSM = require('@luauflow/hfsm')
return HFSM.define({name='Invalid', initial='Missing', states={}})
)lua";
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Failed);
    REQUIRE(result.ReloadedModules.empty() && result.Diagnostics.back().find("Invalid initial root state") != std::string::npos);
    REQUIRE(world.Vm.GetNameTable().Find("TempNew") == 0);
    expectOld(42, "Root.Old");

    sources["@acceptance/machine.luau"] = good;
    setVersion("New", 5);
    REQUIRE(world.Vm.HotReload(changed, result) == HotReloadStatus::Ok);
    REQUIRE(result.MigratedEntities == 3 && result.ReloadedModules.size() == 4);
    REQUIRE(result.ReloadedModules.front() == "@acceptance/a" && result.ReloadedModules.back() == "@acceptance/entry");
    world.Signal(target, "ReloadPing");
    world.Begin(3);
    FrameReader reader(world.Vm.GetOutboundView());
    const auto cancel = reader.Next();
    REQUIRE(cancel.Target.GetEntityId() == target.GetEntityId() && Payload<Core::CancelAction>(cancel).Token == moving.Token);
    REQUIRE(Payload<Core::EmitSignal>(reader.Next()).Param == 45);
    REQUIRE(reader.Next().Target.GetEntityId() == target.GetEntityId());
    reader.ExpectEnd();
    world.Vm.EndStep();
    expectOld(45, "Root.New");

    sources["@luauflow-gen/Core.buffer.gen.luau"] = "return {Module='Core', SchemaHashLo=0, SchemaHashHi=0}";
    const std::string_view generated[] = {"@luauflow-gen/Core.buffer.gen.luau"};
    REQUIRE(world.Vm.HotReload(generated, result) == HotReloadStatus::Ok);
    REQUIRE(result.ReloadedModules.empty() && result.Diagnostics.size() == 1 &&
        result.Diagnostics.front().find("SchemaHash mismatch") != std::string::npos);
    expectOld(45, "Root.New");

    sources["@acceptance/a.luau"] = "require('@luauflow/core').name('CommittedName'); return {leaf='New', value=9}";
    const std::string_view mixed[] = {generated[0], changed[0]};
    REQUIRE(world.Vm.HotReload(mixed, result) == HotReloadStatus::Ok);
    REQUIRE(result.ReloadedModules.size() == 4 && result.Diagnostics.size() == 1);
    REQUIRE(world.Vm.GetNameTable().Find("CommittedName") != 0);
    expectOld(49, "Root.New"); // Rebuilt handlers with the same active leaf and action.
    for (const std::string_view module : {"@luauflow/boot.luau", "@luauflow/step"})
        REQUIRE(world.Vm.HotReload({&module, 1}, result) == HotReloadStatus::RestartRequired);

    World deterministic;
    deterministic.EnableDeterministicExecution();
    deterministic.SetEntry("");
    deterministic.Boot();
    REQUIRE(deterministic.Vm.HotReload(changed, result) == HotReloadStatus::DisabledInDeterministic);

    ReloadPostStepAndIndirectImports();
    ReloadProtocolBindings();
    DeterministicDebugOutput();
    EntityTerminalDelivery();
}
}

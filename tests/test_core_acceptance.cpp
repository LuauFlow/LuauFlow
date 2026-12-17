// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#if !defined(LUAUFLOW_SHARED)
#include "lua.h"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>

namespace acceptance
{
namespace
{
constexpr std::string_view Echo = R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local function echo(ctx, payload)
    assert(LF.emitSignal(ctx, payload.Name, payload.Param, payload.Other))
end
HFSM.register(LF.name("Echo"), HFSM.define({
    name = "Echo", initial = "Active", stateNames = { "Active" },
    states = { Active = { on = { Signal = echo }, eventNames = { "Signal" } } },
}))
LF.name("EchoSignal")
)lua";

void DespawnClearsPooledActionAndWait()
{
    World world;
    world.SetFixture("despawn_pool.luau");
    world.Boot();
    const auto first = world.Spawn("PoolAction", 1);
    world.Begin(1);
    const auto firstAction = FrameReader(world.Vm.GetOutboundView()).Next();
    REQUIRE(firstAction.Target.GetEntityId() == first.GetEntityId());
    REQUIRE(Payload<Core::EmitSignal>(firstAction).Param == 1);
    world.Vm.EndStep();

    REQUIRE(world.Vm.DestroyEntity(first, 0));
    world.Begin(1);
    const auto cancel = FrameReader(world.Vm.GetOutboundView()).Next();
    REQUIRE(cancel.Target.GetEntityId() == first.GetEntityId());
    REQUIRE(Payload<Core::CancelAction>(cancel).Token == 1);
    world.Vm.EndStep();

    const auto second = world.Spawn("PoolAction", 2);
    REQUIRE(second.GetEntityId() != first.GetEntityId());
    world.Begin(1);
    const auto replacement = FrameReader(world.Vm.GetOutboundView()).Next();
    REQUIRE(replacement.Target.GetEntityId() == second.GetEntityId());
    REQUIRE(Payload<Core::EmitSignal>(replacement).Param == 1);
    world.Vm.EndStep();
}

void SchedulerWithoutPresentationAndZeroGC()
{
    World world;
    world.Config.GCStepBudgetKB = 0;
    world.SetFixture("scheduler.luau");
    world.Boot();
    const auto entity = world.Spawn("SchedulerOnly");
    world.Begin(1);
    REQUIRE(Payload<Core::EmitSignal>(FrameReader(world.Vm.GetOutboundView()).Next()).Param == 2);
    world.Vm.EndStep();

    constexpr std::uint32_t warmup = 100;
    constexpr std::uint32_t steady = 600;
    std::uint64_t before = 0;
    for (std::uint32_t cycle = 0; cycle < warmup + steady; ++cycle)
    {
        if (cycle == warmup)
            before = world.Vm.GetStats().AllocatedBytes;
        world.Signal(entity, "FinishSkill", static_cast<std::int32_t>(cycle % 2 ? Result::Failed : Result::Cancelled));
        world.Begin(1);
        FrameReader reader(world.Vm.GetOutboundView());
        const auto message = reader.Next();
        const auto expected = 2 * (cycle + 2);
        REQUIRE(message.Target.GetEntityId() == entity.GetEntityId());
        REQUIRE(Payload<Core::EmitSignal>(message).Param == static_cast<std::int32_t>(expected));
        reader.ExpectEnd();
        world.Vm.EndStep();
    }
    const auto bytes = world.Vm.GetStats().AllocatedBytes - before;
    std::printf("Core.SchedulerWithoutPresentationAndZeroGC: %llu bytes / %u steady frames\n",
        static_cast<unsigned long long>(bytes), steady);
    REQUIRE(bytes == 0);

    world.Signal(entity, "FinishSkill", static_cast<std::int32_t>(Result::Interrupted));
    world.Begin(1);
    const auto cancelled = Payload<Core::CancelAction>(FrameReader(world.Vm.GetOutboundView()).Next());
    REQUIRE(cancelled.Token == 2 * (warmup + steady + 1));
    world.Vm.DispatchOutbound();
    world.Vm.EndStep();
    world.Begin(0);
    ExpectInbound(world, {}); // A control without async_token_field never synthesizes a receipt.
    world.Vm.EndStep();

    DespawnClearsPooledActionAndWait();
}

void MultiFrameWithGC()
{
    World world;
    world.SetEntry(Echo);
    world.Boot();
    const auto entity = world.Spawn("Echo");
    for (int i = 1; i <= 8; ++i)
    {
        world.Signal(entity, "EchoSignal", -i);
        world.Begin(1);
        const auto message = FrameReader(world.Vm.GetOutboundView()).Next();
        REQUIRE(message.Target.GetEntityId() == entity.GetEntityId());
        REQUIRE(Payload<Core::EmitSignal>(message).Param == -i);
        world.Vm.EndStep();
        REQUIRE(world.Vm.CollectGarbage());
    }
}

void LookAtInvalidation()
{
    World world(true);
    Presentation::RegisterSchema(world.Vm.GetSchemaRegistry());
    world.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local P = require("@luauflow/presentation")
local S = require("@luauflow/scheduler")
local target
HFSM.register(LF.name("Observer"), HFSM.define({
    name = "Observer", initial = "Idle",
    states = { Idle = {
        enter = function(ctx) if ctx.spawnFlags == 1 then target = ctx.id end end,
        run = function(ctx)
            if ctx.spawnFlags ~= 0 then return end
            P.setLookAt(ctx, target)
            S.waitFrames(ctx, 2)
            P.setStance(ctx, 3)
            P.setFlag(ctx, 1, true)
        end,
    } },
}))
)lua");
    world.Boot();
    const auto target = world.Spawn("Observer", 1);
    const auto observer = world.Spawn("Observer");
    world.Step(2);
    REQUIRE(world.Vm.DestroyEntity(target, 0));
    const auto replacement = world.Spawn("Observer", 1);
    REQUIRE(target.GetSlot() == replacement.GetSlot() && target != replacement);
    world.Begin(2);
    FrameReader frame(world.Vm.GetOutboundView());
    for (unsigned i = 0; i < 2; ++i)
    {
        const auto message = frame.Next();
        ActionTicket unused;
        REQUIRE(world.Vm.AcquireActionTicket(i, unused) == lf::LF_TICKET_NO_TICKET_VALID);
        REQUIRE(Payload<Presentation::SetSyncedState>(message).LookAt.IsZero());
    }
    world.Vm.EndStep();
    world.Rebind(observer, HostType::Mass, Handoff::ContinueExisting);
    world.Begin(1);
    const auto state = Payload<Presentation::SetSyncedState>(FrameReader(world.Vm.GetOutboundView()).Next());
    REQUIRE(state.LookAt.IsZero() && state.Stance == 3 && static_cast<uint32_t>(state.StateFlags) == 1);
    ActionTicket unused;
    REQUIRE(world.Vm.AcquireActionTicket(0, unused) == lf::LF_TICKET_NO_TICKET_VALID);
    world.Vm.EndStep();
    world.Step();
}

void GrowTwiceAndExactOverflow()
{
    World world(true);
    Presentation::RegisterSchema(world.Vm.GetSchemaRegistry());
    world.Config.InitialOutboundBytes = 32;
    world.Config.MaxBufferBytes = 128;
    world.SetFixture("growth.luau");
    world.Boot();
    const auto first = world.Spawn("Growth", 1);
    const auto migrating = world.Spawn("Growth", 2);
    // Each write consumes 28 bytes. 32 -> 64 -> 128 preserves the existing prefix.
    world.Begin(3);
    REQUIRE(world.Vm.GetOutboundCapacity() == 128);
    FrameReader growth(world.Vm.GetOutboundView());
    for (int i = 1; i <= 3; ++i)
    {
        const auto message = growth.Next();
        const auto signal = Payload<Core::EmitSignal>(message);
        REQUIRE(signal.Param == i && signal.Name == world.Vm.GetNameTable().Find("GrowthMarker"));
        REQUIRE(message.Target.GetEntityId() == (i == 1 ? first : migrating).GetEntityId());
    }
    growth.ExpectEnd();
    world.Vm.EndStep();

    // 32 header bytes + 13 prefix bytes + 22 action bytes are one byte above budget.
    // This second VM exercises a first emission and then a reemission at that limit.
    World limited(true);
    Presentation::RegisterSchema(limited.Vm.GetSchemaRegistry());
    limited.Config.InitialOutboundBytes = 32;
    limited.Config.MaxBufferBytes = 66;
    limited.SetFixture("overflow.luau");
    limited.Boot();
    const auto rejected = limited.Spawn("Overflow", 1);
    limited.Begin(1);
    REQUIRE(FrameReader(limited.Vm.GetOutboundView()).Next().MessageId == Core::RequestDespawn::MessageId);
    REQUIRE(limited.Vm.GetStats().OverflowCount == 1);
    limited.Vm.EndStep();
    const auto active = limited.Spawn("Overflow", 2);
    limited.Begin(1);
    const auto original = limited.Acquire();
    REQUIRE(original.Handle == active && original.Token == 1);
    limited.Vm.EndStep();
    REQUIRE(limited.Vm.DestroyEntity(rejected, 0));
    limited.Step(); // Free the only lifecycle event in this frame.
    const auto moved = limited.Rebind(active, HostType::Mass, Handoff::Reemit);
    limited.Begin(1);
    REQUIRE(FrameReader(limited.Vm.GetOutboundView()).Next().MessageId == Core::RequestDespawn::MessageId);
    REQUIRE(limited.Vm.GetStats().OverflowCount == 2);
    limited.Vm.EndStep();
    REQUIRE(limited.Vm.GetActiveActionToken(moved) == 0);
    limited.Rebind(moved, HostType::Actor, Handoff::ContinueExisting);
    limited.Step(1); // Only the fixture's HostMigrated handler writes a marker.
    limited.Step();

    // Both initial mirrors were dirty while the Outbound prefix took their space.
    world.Begin(2);
    FrameReader retry(world.Vm.GetOutboundView());
    const auto firstMirror = retry.Next();
    const auto secondMirror = retry.Next();
    REQUIRE(firstMirror.Target.GetEntityId() == first.GetEntityId());
    REQUIRE(secondMirror.Target.GetEntityId() == migrating.GetEntityId());
    REQUIRE(Payload<Presentation::SetSyncedState>(firstMirror).Stance == 1);
    REQUIRE(Payload<Presentation::SetSyncedState>(secondMirror).Stance == 2);
    retry.ExpectEnd();
    world.Vm.EndStep();
    world.Step();
}

void FrameErrorFaultsRuntime()
{
    for (const bool invalidWire : {false, true})
    {
        World world;
        world.SetEntry(invalidWire ? R"lua(
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
local Core = require("@luauflow-gen/Core.buffer.gen")
Step.onPostStep(function()
    assert(Core.write_DebugLog(Wire.out, 0, 1, 1, 1))
    buffer.writeu16(Wire.out.buf, 32, 65535)
end)
)lua" : std::string(Echo) + R"lua(
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
Step.onPostStep(function()
    assert(Wire.out.count == 1)
    error("acceptance frame hook failed")
end)
)lua");
        world.Boot();
        if (!invalidWire)
            world.Signal(world.Spawn("Echo"), "EchoSignal", 123);
        REQUIRE(world.Vm.BeginStep(0.01, 1).Status == StepStatus::Faulted);
        REQUIRE(world.Vm.GetState() == RuntimeState::Faulted);
        REQUIRE(world.Vm.GetOutboundView().Data == nullptr && world.Vfs.Observed == 0);
        REQUIRE(world.Vm.BeginStep(0.01, 2).Status == StepStatus::Faulted);
        REQUIRE(world.Vfs.Log.find(invalidWire ? "Invalid outbound frame" : "acceptance frame hook failed")
            != std::string::npos);
    }
}

void NativeFramePreflight()
{
    World w;
    w.Vfs.Scripts[std::string(Entry)] = R"lua(
local boot = require("@luauflow/boot")
local Step = require("@luauflow/step")
local Schema = require("@luauflow/schema")
local HFSM = require("@luauflow/hfsm")
local Core = require("@luauflow-gen/Core.buffer.gen")
local LF = require("@luauflow/core")
local checkFrame = assert(_G.LF.native.preflightInbound)
local seen = 0
local function parent(ctx, payload)
    assert(payload.Param == 11)
    seen += 1
    table.freeze(payload)
    return "Root.Second"
end
local function second(ctx, payload)
    assert(payload.Param == 12)
    seen += 1
end
HFSM.register(LF.name("Check"), HFSM.define({
    name = "Check", initial = "Root", stateNames = {"Root"},
    states = {Root = {initial = "First", childNames = {"First","Second"},
        on = {Signal = parent}, eventNames = {"Signal"},
        children = {First = {}, Second = {on = {Signal = second}, eventNames = {"Signal"}}}
    }}
}))
LF.name("Test")
local function run()
    local b, out, dt, frame = coroutine.yield()
    while true do
        assert(checkFrame(b))
        if frame == 2 then
            local copy = buffer.create(buffer.len(b))
            buffer.copy(copy,0,b)
            assert(not checkFrame(copy))
            for _, candidate in ipairs({copy,b}) do
                buffer.writeu16(candidate,60,Core.Id.EmitSignal)
                assert(not pcall(Step.stepOnce,candidate,out,dt,frame) and seen==0)
                buffer.writeu16(candidate,60,Core.Id.Signal)
                buffer.writeu16(candidate,62,65535)
                assert(not pcall(Schema.assertFrame,candidate,frame))
                buffer.writeu16(candidate,62,16)
            end
        end
        local n,count = Step.stepOnce(b,out,dt,frame)
        assert(frame ~= 2 or seen == 2)
        b,out,dt,frame = coroutine.yield(n,count)
    end
end
return {stepLoop=run,schemaHashes=boot.schemaHashes}
)lua";
    w.Boot();
    const auto actor = w.Spawn("Check");
    w.Step();
    w.Signal(actor, "Test", 11);
    w.Signal(actor, "Test", 12);
    w.Step();
}

void EventConsumerSelection()
{
    World isolated;
    isolated.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local function onSignal(ctx, p)
    if p.Param == 1 then
        setmetatable(ctx.active, {__len = function() error("poisoned active path") end})
    else
        assert(LF.emitSignal(ctx, p.Name, p.Param))
    end
end
HFSM.register(LF.name("Poison"), HFSM.define({name="Poison", initial="A", states={A={on={Signal=onSignal}}}}))
)lua");
    isolated.Boot();
    const auto bad = isolated.Spawn("Poison");
    const auto good = isolated.Spawn("Poison");
    isolated.Step();
    isolated.Signal(bad, "Poison", 1);
    isolated.Signal(bad, "Poison", 2);
    isolated.Signal(good, "Poison", 3);
    isolated.Begin(1);
    REQUIRE(Payload<Core::EmitSignal>(FrameReader(isolated.Vm.GetOutboundView()).Next()).Param == 3);
    isolated.Vm.EndStep();

    World w;
    w.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local name = LF.name("Pick")
local old, calls = nil, 0
local function receive(ctx, p)
    calls += 1
    assert(not old or not rawequal(old,p))
    assert(p.Name == name and p[1] == nil and not p.extra)
    if p.Param == 1 then
        for i=1,4096 do p[i]=i end
    elseif p.Param == 2 then
        setmetatable(p,{__metatable=false})
    elseif p.Param == 3 then
        table.freeze(p)
    else
        assert(calls == 4 and LF.emitSignal(ctx,name,p.Param))
        return "Quiet"
    end
    old=p
end
local function consume(ctx)
    local p=Scheduler.waitEvent(ctx,name)
    assert(p.Param==44 and LF.emitSignal(ctx,name,p.Param))
end
HFSM.register(LF.name("PickMachine"), HFSM.define({
    name="PickMachine",initial="A",stateNames={"A","Quiet"},
    states={A={on={Signal=receive},eventNames={"Signal"}},Quiet={run=consume}}
}))
LF.name("Other")
)lua");
    w.Boot();
    auto target = w.Spawn("PickMachine");
    w.Step();
    for (int i=1; i<=4; ++i)
        w.Signal(target, "Pick", i);
    w.Step(1);
    w.Signal(target, "Other", 0);
    w.Signal(target, "Pick", 44);
    w.Signal(target, "Pick", 45);
    w.Begin(1);
    REQUIRE(Payload<Core::EmitSignal>(FrameReader(w.Vm.GetOutboundView()).Next()).Param == 44);
    w.Vm.EndStep();
}

void BufferRoundtrip10K()
{
    using Clock = std::chrono::steady_clock;
    constexpr std::uint32_t count = 10000;
    constexpr auto bytes = 32 + count * (12 + Core::Signal::WireSize);
    World world;
    world.SetEntry(Echo);
    world.Config.InitialInboundBytes = world.Config.InitialOutboundBytes = bytes;
    world.Config.MaxBufferBytes = bytes;
    world.Boot();
    const auto subject = world.Spawn("Echo");
    const auto other = world.Spawn("Echo");
    world.Step();
    const auto name = world.Vm.GetNameTable().Find("EchoSignal");

    std::array<double, 3> phases{};
    const auto roundtrip = [&] {
        const auto start = Clock::now();
        for (std::uint32_t i = 0; i < count; ++i)
            world.Send(subject, Core::Signal{name, -static_cast<std::int32_t>(i), other});
        const auto submitted = Clock::now();
        world.Begin(count);
        const auto stepped = Clock::now();
        const auto input = RuntimeTestAccess::Inbound(world.Vm);
        const auto output = world.Vm.GetOutboundView();
        REQUIRE(input.Size == bytes && output.Size == bytes);
        FrameReader incoming(input), outgoing(output);
        for (std::uint32_t i = 0; i < count; ++i)
        {
            const auto sent = incoming.Next();
            const auto received = outgoing.Next();
            const auto in = Payload<Core::Signal>(sent);
            const auto out = Payload<Core::EmitSignal>(received);
            REQUIRE(sent.Target == subject && received.Target.Raw == subject.GetEntityId());
            REQUIRE(in.Name == name && out.Name == name);
            REQUIRE(in.Param == -static_cast<std::int32_t>(i) && out.Param == in.Param);
            REQUIRE(ReadUnaligned<Handle>(sent.Payload + offsetof(Core::Signal, Other)) == other);
            REQUIRE(ReadUnaligned<Handle>(received.Payload + offsetof(Core::EmitSignal, Other)).Raw == other.GetEntityId());
        }
        incoming.ExpectEnd();
        outgoing.ExpectEnd();
        world.Vm.EndStep();
        const auto finish = Clock::now();
        using Ms = std::chrono::duration<double, std::milli>;
        phases[0] += Ms(submitted - start).count();
        phases[1] += Ms(stepped - submitted).count();
        phases[2] += Ms(finish - stepped).count();
        return Ms(finish - start).count();
    };
    roundtrip(); // Prime all buffers and the ticket table with the measured workload.
    while (world.Frame < 600)
        world.Step();

    phases = {};
    std::array<double, 30> times{};
    double total = 0;
    for (auto& time : times)
    {
        time = roundtrip();
        total += time;
    }
    std::sort(times.begin(), times.end());
    const auto p95 = times[(times.size() * 95 + 99) / 100 - 1];
    std::printf("Core.BufferRoundtrip10K: %u inbound + %u outbound, %zu samples, "
        "mean %.3f ms, P95 %.3f ms end-to-end\n", count, count, times.size(), total / times.size(), p95);
    std::printf("Core.BufferRoundtrip10K phases: submit %.3f ms, BeginStep %.3f ms, verify/end %.3f ms\n",
        phases[0] / times.size(), phases[1] / times.size(), phases[2] / times.size());
}

void GhostTokenAndConcurrentWait()
{
    World world;
    world.SetFixture("waiters.luau");
    world.Boot();
    const auto first = world.Spawn("Waiters", 1);
    const auto survivor = world.Spawn("Waiters", 2);
    world.Step();
    world.Step(); // Deliver the valid result and enter both event waits.
    world.Signal(first, "PrivatePayload", 111);
    world.Signal(survivor, "PrivatePayload", 222);
    world.Begin(2);
    FrameReader both(world.Vm.GetOutboundView());
    REQUIRE(Payload<Core::EmitSignal>(both.Next()).Param == 111);
    REQUIRE(Payload<Core::EmitSignal>(both.Next()).Param == 222);
    both.ExpectEnd();
    world.Vm.EndStep();
    REQUIRE(world.Vm.DestroyEntity(first, 0));
    world.Signal(first, "PrivatePayload", 111);
    world.Signal(survivor, "PrivatePayload", 222);
    world.Begin(1);
    REQUIRE(Payload<Core::EmitSignal>(FrameReader(world.Vm.GetOutboundView()).Next()).Param == 222);
    world.Vm.EndStep();
    world.Step();
}

void EventPayloadSnapshot()
{
    for (const bool deterministic : {false, true})
    {
        World world;
        world.SetFixture("snapshots.luau");
        // Isolate script allocation from GC shrinking dormant coroutine stacks.
        world.Config.GCStepBudgetKB = 0;
        if (deterministic) world.EnableDeterministicExecution();
        world.Boot();
        world.Spawn("Queue");
        world.Spawn("Wait");
        world.Spawn("Wait", 1);
        world.Spawn("Rejected");
        world.Begin(2);
        FrameReader first(world.Vm.GetOutboundView());
        REQUIRE(Payload<Core::EmitSignal>(first.Next()).Param == 10);
        REQUIRE(Payload<Core::EmitSignal>(first.Next()).Param == 20);
        world.Vm.EndStep();
        world.Begin(2);
        FrameReader second(world.Vm.GetOutboundView());
        REQUIRE(Payload<Core::EmitSignal>(second.Next()).Param == 37);
        REQUIRE(Payload<Core::EmitSignal>(second.Next()).Param == 38);
        world.Vm.EndStep();
        for (int frame = 0; frame < 100; ++frame) world.Step();
        const auto allocated = world.Vm.GetStats().AllocatedBytes;
        for (int frame = 0; frame < 500; ++frame) world.Step();
        REQUIRE(world.Vm.GetStats().AllocatedBytes == allocated);
    }
}

void EntityErrorIsolation()
{
    for (bool deterministic : {false, true})
    {
        World world;
        world.SetEntry(R"lua(
local H = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Step = require("@luauflow/step")
local marker = LF.name("StillRunning")
local Scheduler = require("@luauflow/scheduler")
local delivered, resumed = 0, 0
local bad, handler, good, exits, formatted = nil, nil, nil, 0, false
local failure = setmetatable({code=7}, {__tostring=function()
    formatted = true
    error("secondary error")
end})
local function run(ctx)
    if ctx.spawnFlags == 1 then bad=ctx error(failure) end
    if ctx.spawnFlags == 2 then handler=ctx return end
    good=ctx
    for i=1,2 do
        local evt = assert(Scheduler.waitEvent(ctx, "Signal"))
        assert(evt.Param == i and evt.extra == nil)
        evt.extra = 7
        table.freeze(evt)
        resumed += 1
    end
end
local function onSignal(ctx, payload)
    if ctx == handler then
        payload.extra = 42
        table.freeze(payload)
        error(failure)
    end
    assert(payload.extra == nil)
    payload.extra = true
    delivered += 1
end
local function exit(ctx)
    if ctx == bad then exits+=1 error("exit error") end
end
H.register(LF.name("Isolated"), H.define({name="I", initial="A", stateNames={"A"},
    states={A={run=run, exit=exit, eventNames={"Signal"}, on={Signal=onSignal}}}}))
Step.onPostStep(function()
    assert(bad._faulted and not good._faulted and exits == 1 and not formatted)
    assert(string.find(bad._error, "table", 1, true))
    if LF.frame() >= 2 then assert(handler._faulted and string.find(handler._error, "table", 1, true)) end
    assert(delivered == LF.frame()-1 and resumed == delivered)
    assert(LF.emitSignal(good,marker,17))
end)
)lua");
        if (deterministic) world.EnableDeterministicExecution();
        world.Boot();
        world.Spawn("Isolated", 1);
        const auto handler = world.Spawn("Isolated", 2);
        const auto good = world.Spawn("Isolated");
        for (int i = 0; i < 3; ++i)
        {
            if (i == 1)
                world.Send(handler, Core::Signal{world.Vm.GetNameTable().Find("StillRunning"), 0, {}},
                    ProducerKey::Make(ProducerDomain::DeterministicSimEntity, handler.GetEntityId(), 1));
            if (i >= 1)
                world.Send(good, Core::Signal{world.Vm.GetNameTable().Find("StillRunning"), i, {}},
                    ProducerKey::Make(ProducerDomain::DeterministicSimEntity, good.GetEntityId(), 1));
            world.Begin(1);
            const auto msg = FrameReader(world.Vm.GetOutboundView()).Next();
            REQUIRE(msg.Target.GetEntityId() == good.GetEntityId() && Payload<Core::EmitSignal>(msg).Param == 17);
            world.Vm.EndStep();
        }
    }
}

void CheckWatchdogIsolation(std::uint32_t interval)
{
    World world;
    world.Config.PerformanceConfig.WatchdogClockInterval = interval;
    world.Config.WatchdogMs = 50;
    world.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Step = require("@luauflow/step")
local bad, spinning, healthy
local function spin()
    while true do end
end
local function swallowTimeouts()
    while true do pcall(spin) end
end
local function run(ctx)
    if ctx.spawnFlags == 1 then
        bad = ctx
        error("entity failed in run")
    elseif ctx.spawnFlags == 2 then
        spinning = ctx
        swallowTimeouts()
    end
    healthy = ctx
end
HFSM.register(LF.name("Isolation"), HFSM.define({
    name = "Isolation", initial = "Active", stateNames = { "Active" },
    states = { Active = { run = run } },
}))
local marker = LF.name("Healthy")
Step.onPostStep(function()
    if not spinning then return end -- optional warmup before spawning the child
    assert(bad._faulted and string.find(bad._error, "entity failed in run", 1, true))
    assert(spinning._faulted and string.find(spinning._error, "Watchdog exceeded", 1, true))
    assert(not healthy._faulted)
    assert(LF.emitSignal(healthy, marker, LF.frame()))
    if LF.frame() == 4 then
        swallowTimeouts()
    end
end)
)lua");
    world.Boot();
    if (interval > 1) world.Step(); // Exercise child recovery on an ordinary sampled Step.
    world.Spawn("Isolation", 1);
    world.Spawn("Isolation", 2);
    const auto healthy = world.Spawn("Isolation", 3);
    for (std::uint32_t i = world.Frame + 1; i <= 3; ++i)
    {
        world.Begin(1);
        const auto message = FrameReader(world.Vm.GetOutboundView()).Next();
        REQUIRE(message.Target.GetEntityId() == healthy.GetEntityId());
        REQUIRE(Payload<Core::EmitSignal>(message).Param == static_cast<std::int32_t>(i));
        world.Vm.EndStep();
    }
    REQUIRE(world.Vm.BeginStep(0.01, 4).Status == StepStatus::Faulted);
    REQUIRE(world.Vm.GetOutboundView().Data == nullptr);
    REQUIRE(world.Vfs.Log.find("Watchdog exceeded") != std::string::npos);

    World bootTimeout;
    bootTimeout.Config.WatchdogMs = 50;
    bootTimeout.Config.BootWatchdogMs = 50;
    bootTimeout.SetEntry(R"lua(
local function spin()
    while true do end
end
while true do pcall(spin) end
)lua");
    REQUIRE(!bootTimeout.Vm.Boot(bootTimeout.Config));
    REQUIRE(bootTimeout.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(bootTimeout.Vfs.Log.find("Watchdog exceeded") != std::string::npos);
}

void WatchdogAndErrorIsolation()
{
    CheckWatchdogIsolation(1);
}

void WatchdogClockSampling()
{
    CheckWatchdogIsolation(64);
    struct Provider final : IQueryProvider
    {
        NativeFnMeta Tick{"tick", "() -> ()", [](lua_State*, Runtime&, void*) { return 0; }};
        NativeFnMeta Delay{"delay", "() -> ()", [](lua_State*, Runtime&, void*) {
            std::this_thread::sleep_for(std::chrono::milliseconds(45));
            return 0;
        }};
        NativeFnMeta Methods[2]{Tick, Delay};
        const NativeFnMeta* GetFunctions(std::size_t& n) const override { n = 2; return Methods; }
    } provider;
    for (auto interval : {1u, 8u, 16u, 32u, 64u})
    {
        RuntimeFrameTrace frames[2]{};
        RuntimeTraceRing trace{frames, 2};
        World w;
        REQUIRE(w.Vm.RegisterQueryProvider(&provider));
        w.Config.Trace = &trace;
        w.Config.WatchdogMs = 500;
        w.Config.PerformanceConfig.WatchdogClockInterval = interval;
        w.SetEntry(R"lua(
local tick = LF.query.tick
require("@luauflow/step").onPostStep(function()
    for i = 1, 1500 do tick() end
end)
)lua");
        w.Boot();
        w.Config.PerformanceConfig.WatchdogClockInterval = 0;
        w.Step();
        w.Step();
        REQUIRE(trace.Written == 2 && frames[0].Safepoints > 1500);
        REQUIRE(frames[0].Safepoints == frames[0].ClockReads);
        REQUIRE(frames[1].ClockReads == frames[1].Safepoints / interval + (interval > 1));
    }
    for (auto interval : {0u, 2u, 7u, 128u})
    {
        World w;
        w.Config.PerformanceConfig.WatchdogClockInterval = interval;
        w.SetEntry("");
        REQUIRE(!w.Vm.Boot(w.Config) && w.Vm.GetState() == RuntimeState::Faulted);
    }
    World limited;
    limited.Config.WatchdogMs = 500;
    limited.Config.PerformanceConfig.WatchdogClockInterval = 64;
    RuntimePolicy policy;
    policy.Limits.MaxExecutionSafepoints = 50000;
    REQUIRE(limited.Vm.SetPolicy(policy));
    limited.SetEntry(R"lua(
local core = require("@luauflow/core")
require("@luauflow/step").onPostStep(function()
    if core.frame() > 1 then
        local n = 0
        for i = 1, 60000 do n += i end
        assert(n > 0)
    end
end)
)lua");
    limited.Boot();
    limited.Step();
    REQUIRE(limited.Vm.Step(0.01, 2).Status == StepStatus::Faulted);
    REQUIRE(limited.Vm.GetFaultInfo().Limit == Resource::Safepoints);
    REQUIRE(limited.Vm.GetFaultInfo().Usage == 50001);

    World tail;
    REQUIRE(tail.Vm.RegisterQueryProvider(&provider));
    tail.Config.PerformanceConfig.WatchdogClockInterval = 64;
    tail.Config.WatchdogMs = 15;
    tail.Vfs.Scripts[std::string(Entry)] = R"lua(
local boot = require("@luauflow/boot")
local Step = require("@luauflow/step")
local function loop()
    local b, out, dt, frame = coroutine.yield()
    local n, count = Step.stepOnce(b, out, dt, frame)
    b, out, dt, frame = coroutine.yield(n, count)
    LF.query.delay()
    coroutine.yield(32, 0)
end
return {schemaHashes = boot.schemaHashes, stepLoop = loop}
)lua";
    tail.Boot();
    tail.Step();
    REQUIRE(tail.Vm.BeginStep(0.01, 2).Status == StepStatus::Faulted);
    REQUIRE(tail.Vfs.Log.find("Phase=Step at frame end") != std::string::npos);
    REQUIRE(tail.Vm.GetOutboundView().Data == nullptr);
}

void WatchdogPhaseBudgets()
{
    using namespace std::chrono_literals;
    World world;
    world.Config.WatchdogMs = 15;
    world.Config.FirstStepWatchdogMs = 500;
    world.SetEntry(R"lua(
local Step = require("@luauflow/step")
local LF = require("@luauflow/core")
Step.onPostStep(function()
    if LF.frame() == 72 then require("./first") else require("./later") end
    for i = 1, 100 do assert(i > 0) end
end)
)lua");
    world.Vfs.Scripts["@acceptance/first.luau"] = "return true";
    world.Vfs.Scripts["@acceptance/later.luau"] = "return true";
    world.Vfs.DelayOnRead = Entry;
    world.Vfs.ReadDelay = 70ms;
    world.Boot();
    REQUIRE(world.Vm.GetBootTimings().BudgetMs == 2000 && world.Vm.GetBootTimings().ReadMs >= 60);
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        REQUIRE(world.Vm.BeginStep(-1, 72).Status == StepStatus::InvalidArgument);
        RuntimeTestAccess::SetPhase(world.Vm, RuntimeTestAccess::FramePhase::Ready);
        REQUIRE(world.Vm.BeginStep(0.01, 72).Status == StepStatus::Busy);
        RuntimeTestAccess::SetPhase(world.Vm, RuntimeTestAccess::FramePhase::Idle);
        world.Vfs.DelayOnRead = "@acceptance/first.luau";
        REQUIRE(world.Vm.Step(0.01, 72).Status == StepStatus::Ok);
        const std::string_view paths[] = {"@acceptance/first"};
        HotReloadResult result;
        REQUIRE(world.Vm.HotReload(paths, result) == HotReloadStatus::Ok);
        REQUIRE(world.Vm.GetHotReloadTimings().BudgetMs == 1000);
        world.Vfs.DelayOnRead = "@acceptance/later.luau";
        REQUIRE(world.Vm.Step(0.01, 73).Status == StepStatus::Faulted);
        REQUIRE(world.Vfs.Log.find("Phase=Step Budget=15ms") != std::string::npos);
        if (!attempt)
            REQUIRE(world.Vm.Reboot());
    }

    for (const bool globalDisable : {false, true})
    {
        World off;
        off.Config.WatchdogMs = globalDisable ? 0 : 5;
        off.Config.BootWatchdogMs = off.Config.HotReloadWatchdogMs = globalDisable ? 1 : 0;
        off.Config.FirstStepWatchdogMs = globalDisable ? 1 : 0;
        off.Vfs.ReadDelay = 25ms;
        off.Vfs.DelayOnRead = Entry;
        off.SetEntry("require('@luauflow/step').onPostStep(function() require('./slow') end)");
        off.Vfs.Scripts["@acceptance/slow.luau"] = "return true";
        off.Boot();
        off.Vfs.DelayOnRead = "@acceptance/slow.luau";
        off.Step();
        HotReloadResult result;
        const std::string_view paths[] = {"@acceptance/slow"};
        REQUIRE(off.Vm.HotReload(paths, result) == HotReloadStatus::Ok);
        REQUIRE(!off.Vm.GetBootTimings().BudgetMs && !off.Vm.GetHotReloadTimings().BudgetMs);
    }
    World inherited;
    inherited.Config.WatchdogMs = 20;
    inherited.SetEntry("require('@luauflow/step').onPostStep(function() while true do end end)");
    inherited.Boot();
    REQUIRE(inherited.Vm.Step(0.01, 55).Status == StepStatus::Faulted);
    REQUIRE(inherited.Vfs.Log.find("Phase=FirstStep Budget=20ms") != std::string::npos);
}

void WatchdogReloadRollback()
{
    World world;
    world.Config.WatchdogMs = 100;
    world.Config.HotReloadWatchdogMs = 25;
    world.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Wire = require("@luauflow/wire")
local P = require("@luauflow-gen/CorePresentation.buffer.gen")
local value = require("./policy")
local ping = LF.name("Ping")
local function emit(ctx, token)
    return P.write_PlayAction(Wire.out, ctx.id, token, 1, 1000)
end
HFSM.register(LF.name("Active"), HFSM.define({
    name="Active", initial="A", blackboard={n=40}, states={A={
        run=function(ctx) ctx.bb.n += 1; Scheduler.runAction(ctx, emit, nil) end,
        on={Signal=function(ctx) LF.emitSignal(ctx, ping, ctx.bb.n + value) end},
    }},
}))
)lua");
    Presentation::RegisterSchema(world.Vm.GetSchemaRegistry());
    LoadFrameworkScripts(world.Vfs, true);
    auto& policy = world.Vfs.Scripts["@acceptance/policy.luau"];
    policy = "return 1";
    world.Boot();
    const auto target = world.Spawn("Active");
    world.Begin(1);
    const auto ticket = world.Acquire();
    world.Vm.EndStep();
    const std::string_view paths[] = {"@acceptance/policy"};
    for (const bool blockRead : {true, false})
    {
        policy = blockRead ? "return 10" : "while true do end";
        world.Vfs.DelayOnRead = blockRead ? "@acceptance/policy.luau" : "";
        world.Vfs.ReadDelay = std::chrono::milliseconds(55);
        HotReloadResult result;
        REQUIRE(world.Vm.HotReload(paths, result) == HotReloadStatus::Failed);
        REQUIRE(result.MigratedEntities == 0 && result.ReloadedModules.empty());
        REQUIRE(result.Diagnostics.front().find("Watchdog exceeded the execution budget Phase=HotReload Budget=25ms") != std::string::npos);
        REQUIRE(world.Vm.GetHotReloadTimings().TimeoutModule == paths[0]);
        world.Signal(target, "Ping");
        world.Begin(1);
        REQUIRE(Payload<Core::EmitSignal>(FrameReader(world.Vm.GetOutboundView()).Next()).Param == 42);
        std::vector<EntityDebugSnapshot> snapshots;
        const std::uint64_t ids[] = {target.GetEntityId()};
        REQUIRE(world.Vm.GetEntityDebugSnapshots(ids, snapshots) && snapshots.size() == 1);
        REQUIRE(snapshots[0].ActionToken == ticket.Token && snapshots[0].HostEpoch == ticket.StartEpoch);
        world.Vm.EndStep();
    }
    world.Complete(ticket);
    world.Step();
    policy = "return 2";
    HotReloadResult result;
    REQUIRE(world.Vm.HotReload(paths, result) == HotReloadStatus::Ok);
    REQUIRE(!world.Vm.GetHotReloadTimings().TimedOut && world.Vm.GetHotReloadTimings().TimeoutModule.empty());
}

void ModuleLoadTiming()
{
    World world;
    world.SetEntry("assert(require('./outer') == require('./inner'))");
    world.Vfs.Scripts["@acceptance/outer.luau"] = "return require('./inner')";
    world.Vfs.Scripts["@acceptance/inner.luau"] = "return {}";
    world.Vfs.DelayOnRead = "@acceptance/inner.luau";
    world.Vfs.ReadDelay = std::chrono::milliseconds(80);
    world.Config.WatchdogMs = 50;
    world.Boot();
    const auto& t = world.Vm.GetBootTimings();
    REQUIRE(t.ModuleCount == RuntimeTestAccess::ModuleCount(world.Vm));
    REQUIRE(t.SlowestModule == "@acceptance/inner" && t.SlowestModuleMs >= 70 && t.ReadMs >= 70);
    REQUIRE(t.CompileMs > 0 && t.ExecuteMs > 0 && t.LoadMs > 0);
    REQUIRE(t.ReadMs + t.LoadMs + t.CompileMs + t.ExecuteMs + t.CodegenMs <= t.ElapsedMs + 0.001);
    const auto before = t.ElapsedMs;
    for (int i = 0; i < 64; ++i)
        world.Step();
    const auto allocated = world.Vm.GetStats().AllocatedBytes;
    for (int i = 0; i < 256; ++i)
        world.Step();
    REQUIRE(world.Vm.GetStats().AllocatedBytes == allocated);
    REQUIRE(t.ElapsedMs == before && world.Vm.GetHotReloadTimings().ModuleCount == 0);

    // Two individually affordable loads share the entry deadline. The final
    // dependency runs out of time before compiling.
    World chain;
    chain.Config.WatchdogMs = 50;
    chain.Config.BootWatchdogMs = 150;
    chain.Vfs.Scripts[std::string(Entry)] = "return require('./child')";
    chain.Vfs.Scripts["@acceptance/child.luau"] = "return require('@luauflow/boot')";
    chain.Vfs.DelayOnRead = "@acceptance/";
    chain.Vfs.ReadDelay = std::chrono::milliseconds(90);
    REQUIRE(!chain.Vm.Boot(chain.Config));
    REQUIRE(chain.Vm.GetBootTimings().TimeoutModule == "@acceptance/child");
    REQUIRE(chain.Vm.GetBootTimings().ModuleCount == 2);

    World failed;
    failed.Config.WatchdogMs = 50;
    failed.Config.BootWatchdogMs = 30;
    failed.Vfs.DelayOnRead = Entry;
    failed.Vfs.ReadDelay = std::chrono::milliseconds(65);
    failed.SetEntry("");
    REQUIRE(!failed.Vm.Boot(failed.Config));
    const auto& timeout = failed.Vm.GetBootTimings();
    REQUIRE(timeout.TimedOut && timeout.ModuleCount == 1 && timeout.TimeoutModule == "@acceptance/entry");
    REQUIRE(timeout.ReadMs >= 55 && timeout.SlowestModule == timeout.TimeoutModule);
    REQUIRE(timeout.CompileMs == 0 && timeout.LoadMs == 0 && timeout.ExecuteMs == 0);
    REQUIRE(failed.Vfs.Log.find("Phase=Boot Budget=30ms") != std::string::npos);
    REQUIRE(failed.Vfs.Log.find("SlowestModule=@acceptance/entry") != std::string::npos);
    REQUIRE(failed.Vm.GetState() == RuntimeState::Faulted && !RuntimeTestAccess::VmState(failed.Vm));
}

void TimerOrdering()
{
    for (bool deterministic : {false, true})
    {
        World w;
        if (deterministic) w.EnableDeterministicExecution();
        w.SetEntry(R"lua(
local Timer = require("@luauflow/timer")
local function exercise(frames)
    local pending, order = {}, {}
    local function record(i) table.insert(order, i) end
    for i = 1, 1024 do
        pending[i] = Timer.schedule((i*37)%23, frames, record, i)
    end
    for i = 3,1024,3 do Timer.cancel(pending[i]) end
    Timer.fire(22, 22)
    local n = 0
    for due = 0,22 do
        for i = 1,1024 do
            if i%3 ~= 0 and (i*37)%23 == due then
                n += 1
                assert(order[n] == i)
            end
        end
    end
    assert(n == #order)
    local cancelled
    Timer.schedule(40, frames, function()
        Timer.cancel(cancelled)
        Timer.schedule(40, frames, record, -2)
    end)
    cancelled = Timer.schedule(40, frames, record, -1)
    Timer.fire(39,39)
    assert(n == #order)
    Timer.fire(40,40)
    assert(#order == n+1 and order[n+1] == -2)
end
exercise(true)
exercise(false)
)lua");
        w.Boot();
        w.Step();
    }
}

void AdaptiveGC()
{
    World idle, fixed, off, pressure;
    RuntimeFrameTrace samples[4]{};
    RuntimeTraceRing rings[4]{};
    World* worlds[] = {&idle, &fixed, &off, &pressure};
    fixed.Config.PerformanceConfig.GarbageCollection = GCMode::Fixed;
    off.Config.GCStepBudgetKB = 0;
    pressure.Config.GCStepBudgetKB = 16;
    pressure.Config.MaxVMMemoryMB = 4;
    for (unsigned i = 0; i < 4; ++i)
    {
        auto& w = *worlds[i];
        rings[i] = {samples+i, 1};
        w.Config.Trace = rings+i;
        w.SetEntry(i < 3 ? "" : R"lua(
local core = require("@luauflow/core")
local ring = table.create(8)
require("@luauflow/step").onPostStep(function()
    local n = core.frame()
    if n <= 800 then ring[n%8+1] = buffer.create(65536) end
end)
)lua");
        w.Boot();
        REQUIRE(w.Vm.CollectGarbage());
    }
    unsigned skipped = 0, maintenance = 0, full = 0, recovered = 0;
    for (unsigned i = 0; i < 2400; ++i)
    {
        for (auto* w : worlds) w->Step();
        skipped += samples[0].GCBudgetKB == 0;
        maintenance += samples[0].GCBudgetKB == 1;
        REQUIRE(samples[1].GCBudgetKB == 64);
        REQUIRE(samples[2].GCBudgetKB == 0 && samples[2].ExplicitGC == 0);
        REQUIRE(samples[3].GCBudgetKB <= 16);
        full += i < 800 && samples[3].GCBudgetKB == 16;
        recovered += i >= 1600 && samples[3].GCBudgetKB == 0;
    }
    REQUIRE(skipped > 1200 && maintenance > 0 && full > 400 && recovered > 0);
    const auto beforeGC = pressure.Vm.GetStats().VMBytes;
    REQUIRE(pressure.Vm.GetStats().AllocationFailures == 0 && pressure.Vm.CollectGarbage());
    std::printf("Core.AdaptiveGC: idle skipped %u, low work %u, full slices %u, recovered %u, "
                "pressure VM bytes %llu before and %llu after full GC\n",
        skipped, maintenance, full, recovered, static_cast<unsigned long long>(beforeGC),
        static_cast<unsigned long long>(pressure.Vm.GetStats().VMBytes));
    REQUIRE(idle.Vm.Reboot());
    idle.Frame = 0;
    idle.Step();
    REQUIRE(samples[0].GCBudgetKB <= 8);

    World pool;
    pool.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local Scheduler = require("@luauflow/scheduler")
local core = require("@luauflow/core")
HFSM.register(core.name("Pool"), HFSM.define({
    name = "Pool", initial = "A", stateNames = {"A"},
    states = { A = {run = function(ctx) Scheduler.wait(ctx, 2) end} },
}))
)lua");
    pool.Boot();
    std::array<Handle, 256> ids{};
    std::uint64_t steady = 0;
    for (unsigned wave = 0; wave < 20; ++wave)
    {
        for (auto& id : ids) id = pool.Spawn("Pool", 0, HostType::Mass);
        pool.Step();
        std::vector<std::uint64_t> targets;
        for (auto id : ids) targets.push_back(id.GetEntityId());
        std::vector<EntityDebugSnapshot> snapshots;
        REQUIRE(pool.Vm.GetEntityDebugSnapshots(targets, snapshots) && snapshots.size() == targets.size());
        for (const auto& s : snapshots) REQUIRE(s.ActivePath && !s.Faulted);
        for (auto id : ids) REQUIRE(pool.Vm.DestroyEntity(id, 0));
        pool.Step();
        if (wave == 9 || wave == 19)
        {
            REQUIRE(pool.Vm.CollectGarbage());
            const auto bytes = pool.Vm.GetStats().VMBytes;
            if (wave == 9) steady = bytes;
            else REQUIRE(bytes <= steady + 64 * 1024);
        }
    }
}

void Soak10MinGC()
{
    World world;
    world.SetEntry(R"lua(
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")
local ticks = 0
local function run(ctx)
    Scheduler.waitFrames(ctx, ctx.spawnFlags + 1)
    while true do
        ticks += 1
        Scheduler.waitFrames(ctx, 120)
    end
end
HFSM.register(LF.name("Soak"), HFSM.define({
    name = "Soak", initial = "Active", stateNames = { "Active" },
    states = { Active = { run = run } },
}))
Step.onPostStep(function()
    if LF.frame() == 36600 then
        assert(ticks == 30500, "Every entity must execute its scheduled work")
    end
end)
)lua");
    world.Boot();
    for (std::uint32_t i = 0; i < 100; ++i)
        world.Spawn("Soak", i);
    for (std::uint32_t i = 0; i < 600; ++i)
        world.Step();
    REQUIRE(world.Vm.CollectGarbage());
    const auto baseline = world.Vm.GetStats();
#if !defined(LUAUFLOW_SHARED)
    auto* const state = RuntimeTestAccess::VmState(world.Vm);
    const auto heapBaseline = 1024 * lua_gc(state, LUA_GCCOUNT, 0) + lua_gc(state, LUA_GCCOUNTB, 0);
#endif
    constexpr std::size_t samples = 36000;
    std::vector<std::uint64_t> times;
    times.reserve(samples);
    for (std::size_t i = 0; i < samples; ++i)
    {
        const auto priorGC = world.Vm.GetStats().GCNanoseconds;
        world.Step();
        times.push_back(world.Vm.GetStats().GCNanoseconds - priorGC);
    }
    const double bytesPerFrame = static_cast<double>(world.Vm.GetStats().AllocatedBytes - baseline.AllocatedBytes)
        / static_cast<double>(samples);
    std::sort(times.begin(), times.end());
    const auto millis = [](std::uint64_t ns) { return static_cast<double>(ns) / 1000000.0; };
    const auto p95 = millis(times[(samples * 95 + 99) / 100 - 1]);
    const auto p99 = millis(times[(samples * 99 + 99) / 100 - 1]);
    const auto maximum = millis(times.back());
    std::printf("Core.Soak10MinGC: 100 entities, 600 warmup + %zu measured, GC budget %u KiB, "
        "%.3f B/frame, GC P95 %.4f ms (%s), P99 %.4f ms, max %.4f ms\n",
        samples, world.Config.GCStepBudgetKB, bytesPerFrame, p95, p95 < 0.10 ? "target met" : "above target", p99, maximum);
    REQUIRE(bytesPerFrame < 1024 && p99 < 0.15 && maximum < 0.50 && times.back() > 0);
    REQUIRE(world.Vm.CollectGarbage());
    const auto steadyFootprint = world.Vm.GetStats().VMBytes;
    std::printf("Core.Soak10MinGC: allocator bytes after collection %llu at warmup, %llu at finish\n",
        static_cast<unsigned long long>(baseline.VMBytes),
        static_cast<unsigned long long>(steadyFootprint));
#if defined(LUAUFLOW_SHARED)
    // VMBytes includes partially occupied pages. Allow at most one large Luau allocator page.
    constexpr std::uint64_t maxPageBytes = 32 * 1024 - 24;
    REQUIRE(steadyFootprint <= baseline.VMBytes + maxPageBytes);
#else
    const auto heapFinal = 1024 * lua_gc(state, LUA_GCCOUNT, 0) + lua_gc(state, LUA_GCCOUNTB, 0);
    std::printf("Core.Soak10MinGC: logical bytes after collection %d at warmup, %d at finish\n",
        heapBaseline, heapFinal);
    REQUIRE(heapFinal <= heapBaseline);
#endif
    // Luau can retain a partially occupied allocator page. Check that the footprint
    // stays bounded across ten more full timer cycles with the same number of live entities.
    for (std::uint32_t i = 0; i < 1200; ++i)
        world.Step();
    REQUIRE(world.Vm.CollectGarbage());
    REQUIRE(world.Vm.GetStats().VMBytes <= steadyFootprint);
    world.Vm.Shutdown();
    REQUIRE(world.Vfs.Bytes == 0);
}
}

void OomProtectedBoundary()
{
    constexpr auto noFailure = (std::numeric_limits<std::size_t>::max)();
    World startup;
    startup.SetEntry("");
    startup.Vfs.FailAt = 1;
    REQUIRE(!startup.Vm.Boot(startup.Config) && startup.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(startup.Vfs.Log.find("VM allocation failed") != std::string::npos && startup.Vfs.Bytes == 0);
    bool hitTrampoline = false;
    for (std::size_t attempt = 2; attempt <= 32 && !hitTrampoline; ++attempt)
    {
        startup.Vfs.Allocations = 0;
        startup.Vfs.FailAt = attempt;
        startup.Vfs.Log.clear();
        startup.Vm.Boot(startup.Config);
        hitTrampoline = startup.Vfs.Log.find("trampoline allocation failed") != std::string::npos;
        if (hitTrampoline)
            REQUIRE(startup.Vm.GetState() == RuntimeState::Faulted);
        startup.Vm.Shutdown();
        REQUIRE(startup.Vfs.Bytes == 0);
    }
    REQUIRE(hitTrampoline);

    startup.Vfs.FailAt = noFailure;
    startup.Vfs.FailOnRead = "@luauflow/boot.luau";
    REQUIRE(!startup.Vm.Boot(startup.Config) && startup.Vm.GetState() == RuntimeState::Faulted);
    REQUIRE(startup.Vm.GetStats().AllocationFailures > 0 && startup.Vfs.Bytes == 0);
    startup.Vfs.FailOnRead = {};
    startup.Vfs.RejectSize = noFailure;
    startup.Boot();
    startup.Step();

    World growing;
    growing.Config.InitialInboundBytes = 32;
    growing.Config.InitialOutboundBytes = 2048;
    growing.SetEntry(R"lua(
local Core = require("@luauflow-gen/Core.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
HFSM.register(LF.name("OOM"), HFSM.define({
    name = "OOM", initial = "Active", stateNames = { "Active" }, states = { Active = {} },
}))
Step.onPostStep(function()
    if LF.frame() > 2 then return end
    local count = 0
    for i = 1, 180 do
        local old = Wire.out.buf
        local cursor = Wire.out.cursor
        if not Core.write_DebugLog(Wire.out, 0, 1, i, 1) then
            assert(LF.frame() == 1 and count == 80)
            assert(Wire.out.buf == old and Wire.out.cursor == cursor and Wire.out.cap == 2048)
            break
        end
        count += 1
    end
    assert(count == (if LF.frame() == 1 then 80 else 180))
end)
)lua");
    growing.Boot();
    growing.Vfs.RejectSize = 4096;
    for (const auto expected : {80u, 180u})
    {
        growing.Begin(expected);
        FrameReader reader(growing.Vm.GetOutboundView());
        for (std::uint32_t i = 1; i <= expected; ++i)
            REQUIRE(Payload<Core::DebugLog>(reader.Next()).Text == i);
        reader.ExpectEnd();
        growing.Vm.EndStep();
        REQUIRE(growing.Vm.GetStats().AllocationFailures > 0);
        growing.Vfs.RejectSize = noFailure;
        REQUIRE(growing.Vm.CollectGarbage());
    }
    const auto failures = growing.Vm.GetStats().AllocationFailures;
    const auto* inbound = RuntimeTestAccess::InboundData(growing.Vm);
    for (int i = 0; i < 180; ++i)
        growing.Spawn("OOM");
    growing.Vfs.RejectSize = 4096;
    REQUIRE(growing.Vm.BeginStep(0.01, 3).Status == StepStatus::Faulted);
    REQUIRE(growing.Vm.GetStats().AllocationFailures > failures);
    REQUIRE(growing.Vm.GetState() == RuntimeState::Faulted && growing.Vm.GetOutboundView().Data == nullptr);
    REQUIRE(growing.Vfs.Log.find("Could not seal inbound frame") != std::string::npos);
    REQUIRE(RuntimeTestAccess::InboundData(growing.Vm) == inbound &&
        RuntimeTestAccess::InboundCapacity(growing.Vm) == 32);
    growing.Vm.Shutdown();
    REQUIRE(growing.Vfs.Bytes == 0);
}
}

int main(int argc, char** argv)
{
    using namespace acceptance;
    const std::pair<std::string_view, void (*)()> tests[] = {
        {"Protocol.FullCoreSchema", FullCoreSchema},
        {"Protocol.CrossLangBinaryFixture", CrossLangBinaryFixture},
        {"Protocol.ExtendedTypesAndStrictReject", ExtendedTypesAndStrictReject},
        {"Core.SchedulerWithoutPresentationAndZeroGC", SchedulerWithoutPresentationAndZeroGC},
        {"Core.CompletionAuthorityMatrix", CompletionAuthorityMatrix},
        {"Core.RuntimeIsolation", RuntimeIsolation},
        {"Core.RuntimePolicies", RuntimePolicies},
        {"Core.RuntimeQueueConfig", QueueCapacities},
        {"Core.CancellationAndHandoff", CancellationAndHandoff},
        {"Core.CAbiCallbackGuards", CAbiCallbackGuards},
        {"Core.LookAtInvalidation", LookAtInvalidation},
        {"Core.ConfigValidationAndPresets", ConfigValidationAndPresets},
        {"Core.MultiFrameWithGC", MultiFrameWithGC},
        {"Core.GrowTwiceAndExactOverflow", GrowTwiceAndExactOverflow},
        {"Core.FrameErrorFaultsRuntime", FrameErrorFaultsRuntime},
        {"Core.SyncFailureReceiptInDispatch", SyncFailureReceiptInDispatch},
        {"Core.CAbiSmoke", CAbiSmoke},
        {"Core.OomProtectedBoundary", OomProtectedBoundary},
        {"Core.NativeFramePreflight", NativeFramePreflight},
        {"Core.EventConsumerSelection", EventConsumerSelection},
        {"Core.MessageMapDefinition", MessageMapDefinition},
        {"Core.MessageMapReference", MessageMapReference},
        {"Core.MessageMapReload", MessageMapReload},
        {"Core.MessageMapInvalidSchema", MessageMapInvalidSchema},
        {"Core.BufferMappedRoundtrip10K", BufferMappedRoundtrip10K},
        {"Core.BufferMappedTransform10K", BufferMappedTransform10K},
        {"Core.MessageMapDifferentLayouts", MessageMapDifferentLayouts},
        {"Core.MessageMapSingleRow", MessageMapSingleRow},
        {"Core.MessageMapMixedDispatch", MessageMapMixedDispatch},
        {"Core.MessageMapPartialFailure", MessageMapPartialFailure},
        {"Core.MessageMapPolicy", MessageMapPolicy},
        {"Core.MessageMapIsolation", MessageMapIsolation},
        {"Core.FrameworkDriverCompatibility", FrameworkDriverCompatibility},
        {"Core.BufferRoundtrip10K", BufferRoundtrip10K},
        {"Core.BufferBatchView10K", BufferBatchView10K},
        {"Core.BufferBatchForward10K", BufferBatchForward10K},
        {"Core.MixedBatchDispatch", MixedBatchDispatch},
        {"Core.BatchLifetime", BatchLifetime},
        {"Core.BatchOverflow", BatchOverflow},
        {"Core.BatchFixedLayouts", BatchFixedLayouts},
        {"Core.SchemaHashPolicies", SchemaHashPolicies},
        {"Core.HotReloadAtomicTransaction", HotReloadAtomicTransaction},
        {"Core.DebuggerPausedThreadStack", DebuggerPausedThreadStack},
        {"Core.HandleGenerationAndPayload", HandleGenerationAndPayload},
        {"Core.GhostTokenAndConcurrentWait", GhostTokenAndConcurrentWait},
        {"Core.EventPayloadSnapshot", EventPayloadSnapshot},
        {"Core.EntityErrorIsolation", EntityErrorIsolation},
        {"Core.WatchdogAndErrorIsolation", WatchdogAndErrorIsolation},
        {"Core.WatchdogClockSampling", WatchdogClockSampling},
        {"Core.WatchdogPhaseBudgets", WatchdogPhaseBudgets},
        {"Core.WatchdogReloadRollback", WatchdogReloadRollback},
        {"Core.ModuleLoadTiming", ModuleLoadTiming},
        {"Core.TimerOrdering", TimerOrdering},
        {"Core.AdaptiveGC", AdaptiveGC},
        {"Core.GCAdaptiveLowPressure", GCAdaptiveLowPressure},
        {"Core.GCAdaptiveSustainedAllocation", GCAdaptiveSustainedAllocation},
        {"Core.GCAdaptiveBurstRecovery", GCAdaptiveBurstRecovery},
        {"Core.GCAdaptiveMemoryLimit", GCAdaptiveMemoryLimit},
        {"Core.GCAdaptiveMultiRuntime", GCAdaptiveMultiRuntime},
        {"Core.GCAdaptiveLifecycle", GCAdaptiveLifecycle},
        {"Core.GCFixedDeterministicCompatibility", GCFixedDeterministicCompatibility},
        {"Core.GCLargeLiveHeap", GCLargeLiveHeap},
        {"Core.GCLargeTableTraversal", GCLargeTableTraversal},
        {"Core.GCCoroutineStackPressure", GCCoroutineStackPressure},
        {"Core.GCAtomicPressure", GCAtomicPressure},
        {"Core.GCSweepPressure", GCSweepPressure},
        {"Core.GCBurstLifecycle", GCBurstLifecycle},
        {"Core.GCAssistTransfer", GCAssistTransfer},
        {"Core.GCMultiRuntimeIsolation", GCMultiRuntimeIsolation},
        {"Core.Soak10MinGC", Soak10MinGC},
    };
    if (argc == 2)
        for (const auto& [name, run] : tests)
            if (name == argv[1])
            {
                run();
                return 0;
            }
    std::fputs("Expected a registered core acceptance test name\n", stderr);
    return 1;
}

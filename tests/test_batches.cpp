// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#include "fixtures/generated/BatchTypes.buffer.gen.hpp"

namespace acceptance
{
namespace
{
namespace BatchTypes = gen::BatchTypes;
constexpr std::string_view Library = R"lua(
local Core = require("@luauflow-gen/Core.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Scheduler = require("@luauflow/scheduler")
local Step = require("@luauflow/step")
local Wire = require("@luauflow/wire")
local signal = LF.name("B")
local function emit(ctx, param)
    assert(LF.emitSignal(ctx, signal, param))
end
local function row(ctx, p) emit(ctx, p.Param) end
local function register(fn, run, handler)
    HFSM.register(LF.name("Batch"), HFSM.define({
        name = "Batch", initial = "A", stateNames = {"A"},
        states = {A = {on = {Signal = handler or row}, eventNames = {"Signal"},
            onBatch = {Signal = fn}, run = run}},
    }))
end
)lua";

void RoundTrip(bool forward)
{
    World w;
    constexpr unsigned count = 10000;
    w.Config.InitialInboundBytes = w.Config.MaxBufferBytes = 32 + 28 * count;
    w.Config.InitialOutboundBytes = 32;
    w.SetEntry(std::string(Library) + "local forward = " + (forward ? "true" : "false") + R"lua(
local scratch = {}
local rows, calls = 0, 0
register(function(ctx, batch)
    calls += 1
    assert(batch.count == (if calls == 40 then 16 else 256))
    if forward then
        assert(batch:forward(Core.Id.EmitSignal))
    else
        for i = 1, batch.count do
            assert(batch:read(i, scratch))
            assert(LF.emitSignal(ctx, scratch.Name, scratch.Param * 2, scratch.Other))
        end
    end
    rows += batch.count
end, nil, function() error("Unexpected row dispatch") end)
Step.onPostStep(function()
    if LF.frame() > 1 then assert(rows == 10000 and calls == 40) end
    rows, calls = 0, 0
end)
)lua");
    w.Boot();
    const auto owner = w.Spawn("Batch"), other = w.Spawn("Batch");
    w.Step();
    const auto name = w.Vm.GetNameTable().Find("B");
    for (unsigned frame = 0; frame < 3; ++frame)
    {
        for (int i = 0; i < static_cast<int>(count); ++i)
            w.Send(owner, Core::Signal{name, -i, i % 2 ? other : Handle{}});
        w.Begin(count);
        FrameReader out(w.Vm.GetOutboundView());
        for (int i = 0; i < static_cast<int>(count); ++i)
        {
            const auto message = out.Next();
            const auto value = Payload<Core::EmitSignal>(message);
            REQUIRE(message.Target.Raw == owner.GetEntityId() && value.Name == name);
            REQUIRE(value.Param == -i * (forward ? 1 : 2));
            REQUIRE(ReadUnaligned<Handle>(message.Payload + offsetof(Core::EmitSignal, Other)).Raw ==
                (i % 2 ? other.GetEntityId() : 0));
        }
        out.ExpectEnd();
        w.Vm.EndStep();
    }
}

void Expect(World& w, std::initializer_list<std::pair<Handle, int>> expected)
{
    w.Begin(static_cast<std::uint32_t>(expected.size()));
    FrameReader out(w.Vm.GetOutboundView());
    for (const auto& [subject, param] : expected)
    {
        const auto m = out.Next();
        REQUIRE(m.Target.Raw == subject.GetEntityId() && Payload<Core::EmitSignal>(m).Param == param);
    }
    out.ExpectEnd();
    w.Vm.EndStep();
}
}

void BufferBatchView10K() { RoundTrip(false); }
void BufferBatchForward10K() { RoundTrip(true); }

void MixedBatchDispatch()
{
    World w;
    w.SetEntry(std::string(Library) + R"lua(
local Entity = require("@luauflow/entity")
local function run(ctx)
    if ctx.spawnFlags == 3 then
        Entity.setTerminalFallback(ctx, function() return true end, 0)
    elseif ctx.spawnFlags == 1 then
        local p = Scheduler.waitEvent(ctx, "Signal")
        emit(ctx, p.Param + 100)
    end
end
local function batch(ctx, view)
    if ctx.spawnFlags == 2 then
        HFSM.transition(ctx, "Row")
        assert(ctx.active[1].path == "Group")
    end
    emit(ctx, -view.count)
end
HFSM.register(LF.name("Batch"), HFSM.define({
    name="Batch", initial="Group", stateNames={"Group", "Row"},
    states={
        Group={initial="A", childNames={"A"}, children={A={run=run}},
            on={Signal=row}, onBatch={Signal=batch}, eventNames={"Signal"}},
        Row={on={Signal=row}, eventNames={"Signal"}},
    },
}))
)lua");
    w.Boot();
    const auto a = w.Spawn("Batch"), b = w.Spawn("Batch"), c = w.Spawn("Batch", 1), d = w.Spawn("Batch", 2);
    const auto terminal = w.Spawn("Batch", 3);
    w.Step();
    w.Signal(a,"B",1);
    w.Signal(a,"B",2);
    w.Signal(b,"B",3);
    w.Signal(a,"B",4);
    w.Signal(c,"B",5);
    w.Signal(c,"B",6);
    for (int i = 0; i < 258; ++i) w.Signal(d,"B",i);
    Expect(w, {{a,-2},{b,3},{a,4},{c,5},{c,6},{d,-256},{d,256},{d,257},{c,105}});
    w.Signal(c,"B",7);
    w.Signal(c,"B",8);
    Expect(w, {{c,-2}});
    w.Signal(terminal,"B",40);
    w.Signal(terminal,"B",41);
    Expect(w, {{terminal,40},{terminal,41}});

    World det;
    det.EnableDeterministicExecution();
    det.SetEntry(std::string(Library) + "register(function() error('deterministic batches are disabled') end)");
    det.Boot();
    const auto actor = det.Spawn("Batch");
    det.Step();
    const auto signal = det.Vm.GetNameTable().Find("B");
    for (int i : {11,12})
        det.Send(actor, Core::Signal{signal, i, {}}, ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 1, i));
    Expect(det, {{actor,11},{actor,12}});

    World reload;
    const auto entry = [](bool enabled)
    {
        return std::string(Library) + (enabled ?
            "register(function(ctx, view) emit(ctx, -view.count) end)" : "register(nil)");
    };
    reload.SetEntry(entry(false));
    reload.Boot();
    const auto live = reload.Spawn("Batch");
    reload.Step();
    const auto verifyRows = [&](bool enabled)
    {
        reload.Signal(live, "B", 4);
        reload.Signal(live, "B", 7);
        if (enabled) Expect(reload, {{live, -2}});
        else Expect(reload, {{live, 4}, {live, 7}});
    };
    verifyRows(false);
    HotReloadResult result;
    reload.SetEntry(entry(true));
    REQUIRE(reload.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Ok);
    verifyRows(true);
    reload.SetEntry(entry(false) + "\nerror('rollback')");
    REQUIRE(reload.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Failed);
    verifyRows(true);
    reload.SetEntry(entry(false));
    REQUIRE(reload.Vm.HotReload({&Entry, 1}, result) == HotReloadStatus::Ok);
    verifyRows(false);
}

void BatchLifetime()
{
    World w;
    w.SetEntry(std::string(Library) + R"lua(
local last, oldRead, foreign
local dst = {}
register(function(ctx, view)
    if last then
        assert(not pcall(function() return last.count end))
        assert(not pcall(oldRead, last, 1, dst))
        assert(not pcall(function() last:forward(Core.Id.EmitSignal) end))
    end
    assert(not _G.LF.native.resolveHandleInfo(view))
    assert(not pcall(function() view.count = 0 end))
    assert(not pcall(view.read, view, 0, dst))
    assert(not pcall(view.read, view, 1.5, dst))
    assert(not pcall(view.read, view, view.count+1, dst))
    assert(not pcall(view.read, view, 1, table.freeze({})))
    assert(not coroutine.resume(coroutine.create(function() return view.count end)))
    assert(not pcall(HFSM.endBatch, ctx, nil, nil), "scripts must not release the batch owner")
    assert(not pcall(HFSM.beginBatch, ctx), "scripts must not acquire the batch owner")
    assert(not HFSM.bindBatchDriver(function() coroutine.yield() end, {}))
    if foreign and not rawequal(foreign, ctx) then
        local oldA, oldB = getmetatable(foreign), getmetatable(ctx)
        local mt = table.clone(oldB)
        mt.__eq = function() return true end
        setmetatable(foreign, mt)
        setmetatable(ctx, mt)
        local ok, reason = pcall(HFSM.dispatch, foreign, "Signal", dst)
        local switched = pcall(HFSM.transition, foreign, "Active")
        setmetatable(foreign, oldA)
        setmetatable(ctx, oldB)
        assert(not ok and string.find(reason, "Foreign entity dispatch during batch", 1, true))
        assert(not switched)
    end
    foreign, last, oldRead = ctx, view, view.read
    if ctx.spawnFlags == 1 then
        assert(view:forward(Core.Id.EmitSignal))
        error("fail after emission")
    elseif ctx.spawnFlags == 2 then
        coroutine.yield()
    elseif ctx.spawnFlags == 3 then
        local mt = {__eq = function() error("hostile transition equality") end}
        HFSM.transition(ctx, setmetatable({}, mt))
        return setmetatable({}, mt)
    else
        assert(view:read(1, dst))
        emit(ctx, dst.Param)
    end
end)
Step.onPostStep(function()
    if last then
        assert(HFSM.beginBatch == nil and HFSM.endBatch == nil)
        assert(not HFSM.bindBatchDriver(function() return true end, {}))
        assert(getmetatable(last) == nil)
        assert(not pcall(function() return last.count end))
    end
end)
)lua");
    w.Boot();
    const auto bad = w.Spawn("Batch",1), yielding = w.Spawn("Batch",2), good = w.Spawn("Batch");
    const auto hostile = w.Spawn("Batch",3);
    w.Step();
    for (auto target : {bad, yielding, hostile, good})
        for (int i : {10,20}) w.Signal(target,"B",i);
    Expect(w, {{bad,10},{bad,20},{good,10}});
    for (auto target : {bad, yielding, hostile, good})
        for (int i : {30,40}) w.Signal(target,"B",i);
    Expect(w, {{good,30}});

    World limited;
    limited.Config.MaxVMMemoryMB = 4;
    limited.SetEntry(std::string(Library) + R"lua(
register(function(ctx, batch)
    assert(batch:forward(Core.Id.EmitSignal))
    ctx.bb.oversized = buffer.create(8 * 1024 * 1024)
end)
)lua");
    limited.Boot();
    const auto id = limited.Spawn("Batch");
    limited.Step();
    limited.Signal(id, "B", 1);
    limited.Signal(id, "B", 2);
    REQUIRE(limited.Vm.BeginStep(0.01, 2).Status == StepStatus::Faulted);
    const auto& fault = limited.Vm.GetFaultInfo();
    REQUIRE(fault.Kind == FaultKind::ResourceLimit && fault.Limit == Resource::VMBytes);
    REQUIRE(fault.FrameIndex == 2 && fault.Usage >= 8 * 1024 * 1024 && !limited.Vm.GetOutboundView().Data);
}

void BatchOverflow()
{
    World denied;
    RuntimePolicy policy;
    policy.RestrictIntents = true;
    std::uint16_t allowed[] = {Core::RequestDespawn::MessageId};
    policy.Intents = allowed;
    REQUIRE(denied.Vm.SetPolicy(policy));
    denied.SetEntry(std::string(Library) + R"lua(
local ran = false
register(function(ctx, view) ran = view:forward(Core.Id.EmitSignal) end)
Step.onPostStep(function() if LF.frame() == 2 then assert(ran) end end)
)lua");
    denied.Boot();
    const auto owner = denied.Spawn("Batch");
    denied.Step();
    denied.Signal(owner, "B", 1);
    denied.Signal(owner, "B", 2);
    denied.Step(); // the regular policy pass must remove both commands before borrowing

    for (bool quota : {false, true})
    {
        World w;
        w.Config.InitialInboundBytes = w.Config.InitialOutboundBytes = 32;
        w.Config.MaxBufferBytes = quota ? 1024 : 128;
        RuntimePolicy limits;
        if (quota) limits.Limits.MaxOutboundMessagesPerStep = 3;
        REQUIRE(w.Vm.SetPolicy(limits));
        w.SetEntry(std::string(Library) + R"lua(
register(function(ctx, view)
    if LF.frame() == 2 then
        emit(ctx, 17)
        local pos, count = Wire.out.cursor, Wire.out.count
        assert(not view:forward(Core.Id.Signal))
        assert(not view:forward(Core.Id.CancelAction))
        assert(not view:forward(Core.Id.EmitSignal))
        assert(pos == Wire.out.cursor and Wire.out.count == count)
        emit(ctx, 18)
    else
        assert(view:forward(Core.Id.EmitSignal))
    end
end)
)lua");
        w.Boot();
        const auto subject = w.Spawn("Batch");
        w.Step();
        for (int i = 1; i <= 3; ++i) w.Signal(subject,"B",i);
        Expect(w, {{subject,17},{subject,18}});
        if (quota)
            REQUIRE(w.Vm.GetResourceStats().Usage[static_cast<unsigned>(Resource::Outbound)].Rejections == 1);
        else
            REQUIRE(w.Vm.GetStats().OverflowCount > 0);
        for (int i = 1; i <= 3; ++i) w.Signal(subject,"B",i);
        Expect(w, {{subject,1},{subject,2},{subject,3}});
    }
}

void BatchFixedLayouts()
{
    World w;
    auto messages = BatchTypes::Messages;
    for (auto& meta : messages)
        if (meta.MessageId == BatchTypes::InvalidVisitorOut::MessageId)
            meta.VisitHandles = [](const std::uint8_t*, std::uint16_t, HandleVisitorFn visitor, void* arg) noexcept
                { return visitor(UINT16_MAX, Handle{}, false, arg); };
    std::string temporary(messages.front().BatchLayout);
    messages.front().BatchLayout = temporary;
    REQUIRE(w.Vm.GetSchemaRegistry().Register("BatchTypes", BatchTypes::SchemaHash, BatchTypes::Imports,
        true, messages, BatchTypes::FlagExtensions) == SchemaStatus::Ok);
    temporary.assign(temporary.size(), 'X');
    SchemaRegistry invalid;
    messages.front().MaxWireSize += 1;
    REQUIRE(invalid.Register("Invalid", 1, {}, false, messages, {}) == SchemaStatus::InvalidMessageMeta);
    w.Vfs.Scripts["@acceptance/BatchTypes.buffer.gen.luau"] =
        ReadTextFile(std::filesystem::path(__FILE__).parent_path() / "fixtures/generated/BatchTypes.buffer.gen.luau");
    w.Vfs.Scripts[std::string(Entry)] = R"lua(
local P = require("@acceptance/BatchTypes.buffer.gen")
local Core = require("@luauflow-gen/Core.buffer.gen")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Schema = require("@luauflow/schema")
Schema.register(P)
local boot = require("@luauflow/boot")
local scratch = {}
local buf = buffer.create(18)
local Wire = require("@luauflow/wire")
local function compare(value)
    buffer.writeu16(buf, 0, 73)
    Wire.writeFixed(buf, 2, value)
    buffer.writeu32(buf, 10, 77)
    buffer.writeu32(buf, 14, 0xABCD1234)
    local a, b = {}, {}
    assert(P.open_RecordIn(buf,0,18,a) and P.read_RecordIn(buf,0,18,b,true))
    assert(a.Record.Key == b.Record.Key and a.Record.Detail.Amount == value and b.Record.Detail.Amount == value)
    assert(a.Record.Detail.Goal == 0x12340000004D and b.Record.Detail.Goal == a.Record.Detail.Goal)
end
compare(9007199254740992)
compare(-9007199254740992)
local function batch(ctx, view)
    assert(view:read(1,scratch) and scratch.Record.Key == 7)
    assert(not view:forward(P.Id.ReorderedOut))
    assert(view:forward(P.Id.RecordOut))
end
local function incompatible(ctx, view)
    assert(not view:forward(P.Id.RequiredOut) and not view:forward(P.Id.AsyncOut))
    assert(not view:forward(P.Id.InvalidVisitorOut))
    assert(view:forward(Core.Id.EmitSignal))
end
local function unexpected() error("Expected a batch") end
HFSM.register(LF.name("Batch"), HFSM.define({
    name="Batch", initial="A", stateNames={"A"},
    states={A={on={RecordIn=unexpected, Signal=unexpected}, eventNames={"RecordIn","Signal"},
        onBatch={RecordIn=batch, Signal=incompatible}}},
}))
LF.name("B")
return boot
)lua";
    w.Boot();
    const auto subject = w.Spawn("Batch");
    w.Step();
    for (int i : {1,2})
        w.Send(subject, BatchTypes::RecordIn{{7, {{i},subject}}});
    w.Signal(subject,"B",10);
    w.Signal(subject,"B",20);
    w.Begin(4);
    FrameReader out(w.Vm.GetOutboundView());
    for (int i : {1,2})
    {
        const auto m = out.Next();
        REQUIRE(m.MessageId == BatchTypes::RecordOut::MessageId && m.PayloadSize == 18);
        REQUIRE(ReadUnaligned<Fixed>(m.Payload+2).Raw == i);
        REQUIRE(ReadUnaligned<Handle>(m.Payload+10).Raw == subject.GetEntityId());
    }
    for (int i : {10,20}) REQUIRE(Payload<Core::EmitSignal>(out.Next()).Param == i);
    out.ExpectEnd();
    w.Vm.EndStep();
}
}

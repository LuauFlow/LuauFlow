// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "runtime_test_support.hpp"
#include "luauflow/c_api.h"
#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"
#include "luauflow/runtime.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
#include <string_view>
#include <vector>

namespace
{
using namespace runtime_test;

constexpr std::uint16_t AsyncId = 0x8000;
constexpr MessageMeta TestMessage{AsyncId, BufferDir::Outbound, 13, 13, 13, true, 1, DispatchMode::Range,
    nullptr, [](const std::uint8_t* payload, std::uint16_t, HandleVisitorFn visitor, void* context) noexcept {
        return visitor(5, ReadUnaligned<Handle>(payload + 5), false, context);
    }};
constexpr std::string_view TestName = "example";

constexpr std::string_view Wire = R"lua(
local function decode(input, visit)
    local r = buffer
    local p = 32
    for i = 1, r.readu32(input, 20) do
        local id, size = r.readu16(input, p), r.readu16(input, p + 2)
        local target = r.readu32(input, p + 4) + bit32.band(r.readu32(input, p + 8), 65535) * 4294967296
        visit(id, target, input, p + 12)
        p += 12 + size
    end
end
local function output(input, out, frame, count, cursor)
    buffer.copy(out, 0, input, 0, 16)
    buffer.writeu16(out, 6, 1)
    buffer.writeu32(out, 16, frame)
    buffer.writeu32(out, 20, count)
    buffer.writeu32(out, 24, cursor - 32)
    buffer.writeu32(out, 28, 0)
    return cursor, count
end
local function msg(out, p, id, size, target)
    buffer.writeu16(out, p, id)
    buffer.writeu16(out, p + 2, size)
    buffer.writeu32(out, p + 4, target % 4294967296)
    buffer.writeu32(out, p + 8, math.floor(target / 4294967296))
end
local function async(out, p, subject, token, other)
    msg(out, p, 0x8000, 13, subject)
    buffer.writeu8(out, p + 12, 9)
    buffer.writeu32(out, p + 13, token)
    buffer.writeu32(out, p + 17, other % 4294967296)
    buffer.writeu32(out, p + 21, math.floor(other / 4294967296))
    return p + 25
end
)lua";

void Script(Host& host, std::string_view body, bool custom = false, std::string_view prewarm = {},
    std::string_view setup = {}, std::string_view coreHash = "0xAA1F6C7F")
{
    std::string code(Wire);
    code += setup;
    code += "\nlocal function stepLoop()\n";
    code += prewarm;
    code += "\nlocal input, out, dt, frame = coroutine.yield()\nwhile true do\n";
    code += body;
    code += "\nlocal bytes, count = output(input, out, frame, count or 0, cursor or 32)\n";
    code += "input, out, dt, frame = coroutine.yield(bytes, count)\nend\nend\n";
    code += "return {stepLoop=stepLoop, schemaHashes={Core={SchemaHashLo=";
    code += coreHash;
    code += ",SchemaHashHi=0xA0F1EF27}";
    if (custom)
        code += ",Test={SchemaHashLo=9,SchemaHashHi=0}";
    code += "}}";
    host.Scripts["@luauflow/boot.luau"] = std::move(code);
}

void Register(Runtime& runtime, bool custom = false)
{
    Core::RegisterSchema(runtime.GetSchemaRegistry());
    if (custom)
    {
        REQUIRE(runtime.GetSchemaRegistry().Register("Test", 9, {}, true, {&TestMessage, 1}, {}) == SchemaStatus::Ok);
    }
}

void TrustTestSource(Runtime& runtime, Host& expected)
{
    // Exercise a host policy that permits only the pinned fixture sources.
    REQUIRE(runtime.RegisterDeterministicScriptValidator(
        [](void* context, const char* path, const char* bytes, std::size_t size) {
            const auto& scripts = static_cast<const Host*>(context)->Scripts;
            const auto source = scripts.find(path);
            return source != scripts.end() && source->second == std::string_view(bytes, size);
        }, &expected));
}

void TestBootAndFrames()
{
    Host host;
    Runtime runtime;
    Register(runtime);
    host.Scripts["@fixture/lib/helper.luau"] = "return table.freeze({ ready = true })";
    REQUIRE(runtime.RegisterScriptRoot("@fixture", "unused"));
    Script(host, R"lua(
assert(dt == 0.125)
assert(require("@fixture/lib/../lib/helper.luau") == helper)
)lua", false, "assert(helper.ready and require == beforeRequire)", R"lua(
local beforeRequire = require
local helper = require("@fixture/lib/helper")
assert(type(LF.native.internName) == "function" and LF.enabledModules[1] == "Core")
assert(LF.native.actionId == nil)
assert(not pcall(function() LF.native.internName = nil end))
assert(not pcall(function() LF.query.bogus = 1 end))
assert(not pcall(require, "@fixture/../../boot"))
)lua");
    REQUIRE(runtime.Boot(host.Config()));
    REQUIRE(runtime.GetRuntimeId() != 0 && runtime.GetState() == RuntimeState::Running);
    for (std::uint32_t frame = 1; frame <= 12; ++frame)
    {
        REQUIRE(runtime.BeginStep(0.125, frame).Status == StepStatus::Ok);
        const auto view = runtime.GetOutboundView();
        REQUIRE(view.Size == sizeof(FrameHeader));
        REQUIRE(runtime.BeginStep(0.125, frame + 1).Status == StepStatus::Busy);
        runtime.EndStep();
        REQUIRE(runtime.GetOutboundView().Data == nullptr);
        REQUIRE(runtime.CollectGarbage());
    }
    REQUIRE(runtime.BeginStep(0.125, 12).Status == StepStatus::InvalidArgument);
    REQUIRE(host.Observed == 12 && host.Released == 2 && runtime.GetStats().PeakVMBytes != 0);
    const auto firstId = runtime.GetRuntimeId();
    REQUIRE(runtime.Reboot() && runtime.GetRuntimeId() != firstId);
    runtime.Shutdown();
    REQUIRE(host.Bytes == 0 && runtime.GetState() == RuntimeState::Uninitialized);

    Script(host, "", false, "", "", "0");
    REQUIRE(!runtime.Boot(host.Config()));
    REQUIRE(runtime.GetState() == RuntimeState::Faulted && host.Bytes == 0);
    REQUIRE(host.Log.find("SchemaHash mismatch for Core") != std::string::npos);
    host.Scripts["@luauflow/boot.luau"] = "return require('./boot.luau')";
    REQUIRE(!runtime.Reboot() && host.Log.find("Circular script require") != std::string::npos);
    REQUIRE(host.Log.find("out of memory") == std::string::npos);
}

void TestFrameFailures()
{
    for (const auto body : {"error('frame failed')", "do return end", "local cursor = 1",
             "local count = 1", "frame += 1", "local count, cursor = 1, 44; msg(out, 32, 0xffff, 0, 0)"})
    {
        Host host;
        Runtime runtime;
        Register(runtime);
        Script(host, body);
        REQUIRE(runtime.Boot(host.Config()));
        REQUIRE(runtime.BeginStep(0.01, 1).Status == StepStatus::Faulted);
        REQUIRE(runtime.GetState() == RuntimeState::Faulted && !runtime.GetOutboundView().Data && host.Observed == 0);
        REQUIRE(runtime.BeginStep(0.01, 2).Status == StepStatus::Faulted);
    }
    Host host;
    Runtime runtime;
    Register(runtime);
    Script(host, "while true do end");
    auto config = host.Config();
    config.WatchdogMs = 150;
    REQUIRE(runtime.Boot(config));
    REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Faulted);
    REQUIRE(host.Log.find("Watchdog") != std::string::npos);
}

void TestFailedModuleCache()
{
    Host host;
    Runtime runtime;
    Register(runtime);
    REQUIRE(runtime.RegisterScriptRoot("@fixture", "unused"));
    host.Scripts["@fixture/side.luau"] = "return {}";
    host.Scripts["@fixture/lib/helper.luau"] = "return 'helper'";
    host.Scripts["@fixture/lib/broken.luau"] =
        "require('../side').relative = require; error('initialization failed')";
    host.Scripts["@fixture/syntax.luau"] = "local =";
    Script(host, R"lua(
if frame == 1 then
    for i = 1, 32 do
        assert(not pcall(require, "@fixture/missing" .. i))
    end
    assert(not pcall(require, "@fixture/syntax"))
    assert(not pcall(require, "@fixture/lib/broken"))
    assert(side.relative("./helper") == "helper")
else
    assert(require("@fixture/lib/broken") == 42)
end
)lua", false, {}, "local side = require('@fixture/side')");
    REQUIRE(runtime.Boot(host.Config()));
    REQUIRE(RuntimeTestAccess::ModuleCount(runtime) == 2);
    REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Ok);
    REQUIRE(RuntimeTestAccess::ModuleCount(runtime) == 3);
    host.Scripts["@fixture/lib/broken.luau"] = "return 42";
    REQUIRE(runtime.Step(0.01, 2).Status == StepStatus::Ok);
    REQUIRE(RuntimeTestAccess::ModuleCount(runtime) == 4);
}

void TestControlQueueOom()
{
    Host host;
    Runtime runtime;
    Register(runtime);
    Script(host, "");
    auto config = host.Config();
    unsigned attempts = 0;
    config.InboundAllocation = {[](void* context, std::size_t bytes) noexcept {
        REQUIRE(bytes != 0);
        ++*static_cast<unsigned*>(context);
        return false;
    }, &attempts};
    REQUIRE(!runtime.Boot(config) && runtime.GetState() == RuntimeState::Faulted);
    REQUIRE(attempts == 1 && host.Allocations == 0 && host.Released == 0);
    REQUIRE(host.Log.find("Could not allocate pending inbound control queue") != std::string::npos);
    REQUIRE(runtime.Boot(host.Config()));
}

void TestOom()
{
    Host host;
    Runtime runtime;
    Register(runtime);
    Script(host, "");
    auto config = host.Config();
    REQUIRE(runtime.Boot(config));
    const auto bootAllocations = host.Allocations;
    runtime.Shutdown();
    REQUIRE(host.Bytes == 0);
    bool stateOom = false, trampolineOom = false, setupOom = false, bufferOom = false, entryOom = false;
    for (std::size_t attempt = 1; attempt <= bootAllocations; ++attempt)
    {
        host.Log.clear();
        host.Allocations = 0;
        host.FailAt = attempt;
        const bool ready = runtime.Boot(config);
        stateOom |= host.Log.find("VM allocation failed") != std::string::npos;
        trampolineOom |= host.Log.find("trampoline allocation failed") != std::string::npos;
        setupOom |= host.Log.find("not enough memory") != std::string::npos;
        bufferOom |= host.Log.find("frame buffer allocation failed") != std::string::npos;
        entryOom |= host.Log.find("Cannot load entry module") != std::string::npos;
        REQUIRE(runtime.GetState() == (ready ? RuntimeState::Running : RuntimeState::Faulted));
        runtime.Shutdown();
        REQUIRE(host.Bytes == 0);
    }
    REQUIRE(stateOom && trampolineOom && setupOom && bufferOom && entryOom);
    host.FailAt = (std::numeric_limits<std::size_t>::max)();
    config.MaxVMMemoryMB = 0;
    REQUIRE(!runtime.Boot(config) && runtime.GetStats().AllocationFailures > 0 && host.Bytes == 0);

    config = host.Config();
    config.InitialInboundBytes = config.InitialOutboundBytes = 32;
    Script(host, R"lua(
local previous = out
local b, capacity = LF.native.growOutbound(32, 4096)
if frame == 1 then
    assert(b == nil and capacity == 0 and buffer.len(previous) == 32)
else
    assert(b ~= nil and capacity >= 4096)
    out = b
end
)lua");
    REQUIRE(runtime.Boot(config));
    // Large buffer requests use a dedicated VM allocator block.
    host.RejectSize = 4096;
    REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Ok);
    REQUIRE(runtime.GetStats().AllocationFailures > 0);
    host.RejectSize = (std::numeric_limits<std::size_t>::max)();
    REQUIRE(runtime.BeginStep(0.01, 2).Status == StepStatus::Ok && runtime.GetOutboundCapacity() == 4096);
    runtime.EndStep();
    host.RejectSize = 4096;
    const auto name = runtime.InternName(TestName);
    for (unsigned i = 0; i < 180; ++i)
        REQUIRE(!runtime.CreateEntity(HostType::Actor, name, 0, i).IsZero());
    REQUIRE(runtime.Step(0.01, 3).Status == StepStatus::Faulted);
    REQUIRE(host.Log.find("Could not seal inbound frame") != std::string::npos);
}

void TestRejectionAndPayload()
{
    for (int invalidation : {0, 1, 2})
    {
        Host host;
        Runtime runtime;
        Register(runtime, true);
        Script(host, R"lua(
local count, cursor = 0, 32
if frame == 1 then
    local subject, other = 0, 0
    decode(input, function(id, target)
        if id == 1 then
            if subject == 0 then subject = target else other = target end
        end
    end)
    assert(subject ~= 0)
    cursor, count = async(out, cursor, subject, 42, stale and subject + 16777216 or other), 1
else
    local receipts = 0
    decode(input, function(id, _, b, p)
        if id == 16 then
            receipts += 1
            assert(buffer.readu32(b, p) == 42 and buffer.readu8(b, p + 6) == 1)
        end
    end)
    assert(receipts == (frame == 2 and 1 or 0))
end
)lua", true, {}, invalidation == 1 ? "local stale = true" : "local stale = false");
        REQUIRE(runtime.Boot(host.Config()));
        const auto script = runtime.InternName(TestName);
        const auto handle = runtime.CreateEntity(HostType::Actor, script, 0, 0);
        REQUIRE(!handle.IsZero());
        const auto other = invalidation == 2 ? runtime.CreateEntity(HostType::Actor, script, 0, 0) : Handle{};
        REQUIRE(runtime.BeginStep(0.01, 1).MessageCount == 1);
        if (invalidation == 2)
            REQUIRE(runtime.DestroyEntity(other, 0));
        ActionTicket ticket;
        if (invalidation)
            REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_INVALID);
        runtime.DispatchOutbound();
        runtime.DispatchOutbound();
        runtime.EndStep();
        REQUIRE(runtime.Step(0.01, 2).Status == StepStatus::Ok);
        REQUIRE(runtime.Step(0.01, 3).Status == StepStatus::Ok);
        REQUIRE(host.Observed == 3);
    }
}

struct Dispatcher final : IBufferDispatcher
{
    unsigned Count = 0;
    Handle Target;
    ActionTicket Ticket;

    bool Dispatch(const MessageView& message, Handle target, const ActionTicket* ticket) override
    {
        REQUIRE(message.Target == target);
        Target = target;
        Ticket = ticket ? *ticket : ActionTicket{};
        if (message.MessageId == AsyncId)
        {
            Handle other;
            REQUIRE(message.ReadField(5, other) && other == target);
        }
        ++Count;
        return true;
    }
};

void TestExternalTicketHandoff()
{
    for (bool registerDispatcher : {false, true})
    {
        Host host;
        Dispatcher dispatcher;
        Runtime runtime;
        Register(runtime, true);
        if (registerDispatcher)
            REQUIRE(runtime.RegisterRangeDispatcher(AsyncId, AsyncId, &dispatcher));
        Script(host, R"lua(
local count, cursor = 0, 32
if frame == 1 then
    decode(input, function(id, target)
        assert(id == 1)
        cursor = async(out, cursor, target, 51, 0)
        cursor = async(out, cursor, target, 52, 0)
        count = 2
    end)
else
    assert(buffer.readu32(input, 20) == 1)
    decode(input, function(id, _, b, p)
        assert(id == 16 and buffer.readu32(b, p) == 52 and buffer.readu8(b, p + 6) == 0)
    end)
end
)lua", true);
        REQUIRE(runtime.Boot(host.Config()));
        const auto entity = runtime.CreateEntity(HostType::Actor, runtime.InternName(TestName), 0, 0);
        REQUIRE(!entity.IsZero());
        const auto step = runtime.BeginStep(0.01, 1);
        REQUIRE(step.Status == StepStatus::Ok && step.MessageCount == 2);
        ActionTicket ticket;
        REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_INVALID && ticket.Token == 0);
        REQUIRE(runtime.AcquireActionTicket(1, ticket) == lf::LF_TICKET_OK && ticket.Token == 52);
        runtime.DispatchOutbound();
        REQUIRE(dispatcher.Count == 0);
        REQUIRE(runtime.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == BufferStatus::Ok);
        runtime.EndStep();
        REQUIRE(runtime.Step(0.01, 2).Status == StepStatus::Ok);
    }
}

void TestResumeDebugStep()
{
    struct Provider final : IQueryProvider
    {
        NativeFnMeta Break{"breakStep", "() -> ()",
            [](lua_State* state, Runtime& runtime, void*) { return runtime.BreakDebugStep(state); }};

        const NativeFnMeta* GetFunctions(std::size_t& count) const override
        {
            count = 1;
            return &Break;
        }
    };
    Host host;
    Provider provider;
    Runtime runtime;
    Register(runtime, true);
    REQUIRE(runtime.RegisterQueryProvider(&provider));
    Script(host, R"lua(
local count, cursor = 0, 32
if frame == 1 then
    assert(dt == 0.125)
    decode(input, function(id, target)
        assert(id == 1)
        cursor, count = async(out, cursor, target, 42, 0), 1
    end)
    LF.query.breakStep()
    assert(dt == 0.125 and frame == 1 and buffer.readu32(input, 20) == 1)
    LF.query.breakStep()
else
    assert(frame == 2 and buffer.readu32(input, 20) == 1)
    decode(input, function(id, _, b, p)
        assert(id == 16 and buffer.readu32(b, p) == 42)
    end)
end
)lua", true);
    REQUIRE(runtime.Boot(host.Config()));
    const auto entity = runtime.CreateEntity(HostType::Actor, runtime.InternName(TestName), 0, 0);
    REQUIRE(!entity.IsZero());
    REQUIRE(runtime.ResumeDebugStep().Status == StepStatus::InvalidState);
    REQUIRE(runtime.BeginStep(0.125, 1).Status == StepStatus::DebugPaused);
    REQUIRE(runtime.GetState() == RuntimeState::DebugPaused && !runtime.GetOutboundView().Data);
    REQUIRE(runtime.BeginStep(0.25, 2).Status == StepStatus::DebugPaused);
    runtime.EndStep();
    REQUIRE(runtime.ResumeDebugStep().Status == StepStatus::DebugPaused);
    const auto resumed = runtime.ResumeDebugStep();
    REQUIRE(resumed.Status == StepStatus::Ok && resumed.BytesWritten == 57 && resumed.MessageCount == 1);
    REQUIRE(runtime.GetState() == RuntimeState::Running && runtime.GetOutboundView().Size == resumed.BytesWritten);
    ActionTicket ticket;
    REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_OK && ticket.Handle == entity && ticket.Token == 42);
    REQUIRE(runtime.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == BufferStatus::Ok);
    runtime.EndStep();
    REQUIRE(!runtime.GetOutboundView().Data && host.Observed == 1);
    REQUIRE(runtime.Step(0.25, 2).Status == StepStatus::Ok && host.Observed == 2);

    REQUIRE(runtime.Reboot());
    for (const bool rebootAfterFault : {true, false})
    {
        const auto pausedEntity = runtime.CreateEntity(HostType::Actor, runtime.InternName(TestName), 0, 0);
        REQUIRE(!pausedEntity.IsZero());
        REQUIRE(runtime.BeginStep(0.125, 1).Status == StepStatus::DebugPaused);
        runtime.FaultExternal("host fault while the debugger owns a sealed frame");
        REQUIRE(runtime.GetState() == RuntimeState::Faulted);
        REQUIRE(runtime.ResumeDebugStep().Status == StepStatus::Faulted);
        REQUIRE(!runtime.GetOutboundView().Data && host.Observed == 2);
        if (rebootAfterFault)
        {
            const auto oldRuntimeId = runtime.GetRuntimeId();
            REQUIRE(runtime.Reboot());
            REQUIRE(runtime.GetState() == RuntimeState::Running && runtime.GetRuntimeId() != oldRuntimeId);
            REQUIRE(!runtime.GetHandleRegistry().IsValidExact(pausedEntity));
        }
        else
        {
            runtime.Shutdown();
            REQUIRE(runtime.GetState() == RuntimeState::Uninitialized);
        }
    }
}

void TestMigration()
{
    for (bool determinism : {false, true})
    {
        Host host;
        Runtime runtime;
        Register(runtime, true);
        Dispatcher range, adapter;
        REQUIRE(runtime.RegisterRangeDispatcher(AsyncId, AsyncId + 1, &range));
        REQUIRE(!runtime.RegisterRangeDispatcher(AsyncId - 1, AsyncId, &range));
        REQUIRE(runtime.RegisterHostDispatcher(HostType::Actor, &adapter));
        Script(host, R"lua(
local cursor, count = 32, 0
if frame == 1 then
    decode(input, function(id, target)
        if id == 1 then entity = target end
    end)
    assert(entity ~= 0)
    cursor, count = async(out, 32, entity, 42, entity), 2
    msg(out, cursor, 0x0086, 1, entity)
    buffer.writeu8(out, cursor + 12, 7)
    cursor += 13
else
    local migrations, receipts = 0, 0
    decode(input, function(id, _, b, p)
        if id == 3 then
            migrations += 1
            assert(buffer.readu8(b, p) == 1 and buffer.readu8(b, p + 1) == 128)
            assert(buffer.readu16(b, p + 2) == 1 and buffer.readu16(b, p + 4) == 4)
            assert(buffer.readu32(b, p + 6) == 42 and buffer.readu8(b, p + 10) == 1)
        elseif id == 16 then
            receipts += 1
            assert(buffer.readu32(b, p) == 42 and buffer.readu16(b, p + 4) == 2)
        end
    end)
    assert(migrations == 1 and receipts == 1)
end
)lua", true, {}, "local entity = 0; LF.native.internName('example')");
        auto config = host.Config();
        config.DeterministicExecution = determinism;
        if (determinism)
            TrustTestSource(runtime, host);
        REQUIRE(runtime.Boot(config));
        auto subject = runtime.CreateEntity(HostType::Actor, runtime.InternName(TestName), 0, 0);
        REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Ok);
        REQUIRE(range.Count == 1 && range.Target == subject && range.Ticket.Token == 42);
        REQUIRE(adapter.Count == 1 && adapter.Ticket.Token == 0);
        if (determinism)
            REQUIRE(runtime.GetLastFrameHash() != 0 && runtime.InternName("new") == 0);

        Handle migrated;
        std::uint16_t epoch = 0;
        ActionTicket replacement;
        bool issued = false;
        REQUIRE(runtime.Rebind(subject, HostType::Mass, 1, Core::MigrationHandoffPolicy::ContinueExisting,
            migrated, epoch, replacement, issued));
        REQUIRE(issued && epoch == 2 && replacement.Handle == migrated && replacement.Token == 42);
        REQUIRE(runtime.SubmitActionDone(range.Ticket, Core::ActionResult::Succeeded) == BufferStatus::InvalidTicket);
        const auto producer = ProducerKey::Make(ProducerDomain::DeterministicSimEntity, subject.GetEntityId(), 1);
        REQUIRE(runtime.GetInboundStaging().PushReceiptCandidate(0, replacement, Core::ActionResult::Succeeded, producer)
            == BufferStatus::Ok);
        subject = migrated;
        REQUIRE(runtime.Rebind(subject, HostType::Virtual, 2, Core::MigrationHandoffPolicy::Cancel,
            migrated, epoch, replacement, issued));
        REQUIRE(!issued && epoch == 3);
        subject = migrated;
        REQUIRE(runtime.Rebind(subject, HostType::Custom, 3, Core::MigrationHandoffPolicy::Reemit,
            migrated, epoch, replacement, issued));
        REQUIRE(!issued && epoch == 4);
        REQUIRE(runtime.Step(0.01, 2).Status == StepStatus::Ok);
        if (determinism)
            REQUIRE(runtime.GetLastFrameHash() == Fnv1a64U32LE(Fnv1a64U32LE(Fnv1a64Offset, 2), 0));
    }
}

void TestBackloggedMigration()
{
    Host host;
    Runtime runtime;
    Register(runtime, true);
    Script(host, R"lua(
local cursor, count = 32, 0
if frame == 1 then
    decode(input, function(id, target)
        assert(id == 1)
        subject = target
    end)
elseif frame == 2 then
    decode(input, function(id) assert(id == 1) end)
    cursor, count = async(out, 32, subject, 77, 0), 1
else
    decode(input, function(id, target, b, p)
        assert(id == 3 and target == subject)
        assert(buffer.readu32(b, p + 6) == 77 and buffer.readu8(b, p + 10) == 1)
    end)
    assert(buffer.readu32(input, 20) == 1)
end
)lua", true, {}, "local subject");
    auto config = host.Config();
    config.MaxBufferBytes = 58;
    REQUIRE(runtime.Boot(config));
    const auto name = runtime.InternName(TestName);
    const auto subject = runtime.CreateEntity(HostType::Actor, name, 0, 0);
    REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Ok);
    REQUIRE(!runtime.CreateEntity(HostType::Actor, name, 0, 0).IsZero());
    Handle rebound;
    std::uint16_t epoch = 0;
    ActionTicket ticket;
    bool issued = false;
    REQUIRE(runtime.Rebind(subject, HostType::Virtual, 0, Core::MigrationHandoffPolicy::Reemit,
        rebound, epoch, ticket, issued));
    REQUIRE(runtime.BeginStep(0.01, 2).Status == StepStatus::Ok);
    REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_OK);
    REQUIRE(ticket.Handle == rebound && ticket.StartEpoch == epoch && ticket.Token == 77);
    runtime.EndStep();
    REQUIRE(runtime.Step(0.01, 3).Status == StepStatus::Ok);
}

void TestUndispatchedMigration()
{
    Host host;
    Runtime runtime;
    Register(runtime, true);
    Dispatcher dispatcher;
    REQUIRE(runtime.RegisterRangeDispatcher(AsyncId, AsyncId, &dispatcher));
    Script(host, R"lua(
local cursor, count = 32, 0
if frame == 1 then
    decode(input, function(id, target)
        assert(id == 1)
        subject = target
    end)
    cursor, count = async(out, 32, subject, 77, subject), 1
else
    decode(input, function(id, target, b, p)
        assert(id == 3 and target == subject)
        assert(buffer.readu32(b, p + 6) == 77 and buffer.readu8(b, p + 10) == 2)
    end)
    cursor, count = async(out, 32, subject, 77, subject), 1
end
)lua", true, {}, "local subject");
    REQUIRE(runtime.Boot(host.Config()));
    const auto subject = runtime.CreateEntity(HostType::Actor, runtime.InternName(TestName), 0, 0);
    REQUIRE(runtime.BeginStep(0.01, 1).Status == StepStatus::Ok);
    Handle rebound;
    std::uint16_t epoch = 0;
    ActionTicket ticket;
    bool issued = false;
    REQUIRE(runtime.Rebind(subject, HostType::Virtual, 0, Core::MigrationHandoffPolicy::ContinueExisting,
        rebound, epoch, ticket, issued));
    REQUIRE(!issued && epoch == 2);
    REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_INVALID);
    runtime.DispatchOutbound();
    runtime.EndStep();
    REQUIRE(dispatcher.Count == 0);
    REQUIRE(runtime.Step(0.01, 2).Status == StepStatus::Ok);
    REQUIRE(dispatcher.Count == 1 && dispatcher.Ticket.Handle == rebound && dispatcher.Ticket.StartEpoch == epoch);
}

void TestDispatchRejectionAfterRebind()
{
    struct RebindingDispatcher final : IBufferDispatcher
    {
        explicit RebindingDispatcher(Runtime& runtime) : Owner(runtime) {}
        Runtime& Owner;

        bool Dispatch(const MessageView&, Handle target, const ActionTicket* ticket) override
        {
            REQUIRE(ticket && ticket->StartEpoch == 1);
            Handle rebound;
            std::uint16_t epoch = 0;
            ActionTicket replacement;
            bool issued = false;
            REQUIRE(Owner.Rebind(target, HostType::Mass, 0, Core::MigrationHandoffPolicy::ContinueExisting,
                rebound, epoch, replacement, issued));
            REQUIRE(issued && replacement.Handle == rebound && epoch == 2);
            REQUIRE(ticket->StartEpoch == 1 && ticket->Handle == target);
            return false;
        }
    };
    Host host;
    Runtime runtime;
    RebindingDispatcher dispatcher(runtime);
    Register(runtime, true);
    REQUIRE(runtime.RegisterRangeDispatcher(AsyncId, AsyncId, &dispatcher));
    Script(host, R"lua(
local cursor, count = 32, 0
if frame == 1 then
    decode(input, function(id, target)
        assert(id == 1)
        cursor, count = async(out, 32, target, 77, 0), 1
    end)
else
    local sawMigration, sawFailure = false, false
    decode(input, function(id, _, b, p)
        if id == 3 then
            assert(buffer.readu8(b, p + 10) == 1)
            sawMigration = true
        elseif id == 16 then
            assert(sawMigration and buffer.readu32(b, p) == 77 and buffer.readu16(b, p + 4) == 2)
            assert(buffer.readu8(b, p + 6) == 1)
            sawFailure = true
        end
    end)
    assert(sawMigration and sawFailure)
end
)lua", true);
    REQUIRE(runtime.Boot(host.Config()));
    REQUIRE(!runtime.CreateEntity(HostType::Actor, runtime.InternName(TestName), 0, 0).IsZero());
    REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Ok);
    REQUIRE(runtime.Step(0.01, 2).Status == StepStatus::Ok);
}

void TestQueries()
{
    struct Provider final : IQueryProvider
    {
        Handle Expected;
        unsigned Calls = 0;
        NativeFnMeta Functions[2] = {
            {"hostOnly", "(entity: number) -> ()", Query, this, false},
            {"detQuery", "(entity: number) -> ()", Query, this, true},
        };

        static int Query(lua_State* state, Runtime& runtime, void* context)
        {
            auto& provider = *static_cast<Provider*>(context);
            const auto resolved = runtime.CheckHandle(state, 1);
            REQUIRE(resolved.Handle == provider.Expected);
            ++provider.Calls;
            return 0;
        }

        const NativeFnMeta* GetFunctions(std::size_t& count) const override
        {
            count = std::size(Functions);
            return Functions;
        }
    };
    for (bool deterministic : {false, true})
    {
        Host host;
        Provider provider;
        ActionCatalog catalog;
        Runtime runtime;
        Register(runtime);
        REQUIRE(runtime.RegisterQueryProvider(&provider));
        REQUIRE(!runtime.RegisterQueryProvider(&provider));
        const auto action = runtime.InternName("Attack");
        REQUIRE(catalog.Register({action, 9, 600}, "Attack"));
        Script(host, R"lua(
local entity
decode(input, function(id, target) if id == 1 then entity = target end end)
local handle, epoch = LF.native.resolveHandleInfo(entity)
assert(handle and epoch == 1)
LF.query.detQuery(handle)
LF.query.detQuery(entity)
local missing, missingEpoch = LF.native.resolveHandleInfo(entity + 16777216)
assert(missing == nil and missingEpoch == 0)
assert(LF.actionId(action) == 9 and LF.native.actionId(action) == 9 and LF.native.now() == 1 / 4)
)lua", false, {}, deterministic
            ? R"lua(
assert(LF.query.hostOnly == nil and math.random == nil and gcinfo == nil)
assert(not pcall(tostring, {}) and not pcall(string.format, "%*", {}))
assert(tostring(42) == "42" and string.format("%%* %02d", 9) == "%* 09")
local action = LF.native.internName('Attack')
)lua"
            : "assert(type(LF.query.hostOnly) == 'function'); local action = LF.native.internName('Attack')");
        auto config = host.Config();
        config.ActionCatalog = &catalog;
        config.DeterministicExecution = deterministic;
        if (deterministic)
            TrustTestSource(runtime, host);
        REQUIRE(runtime.Boot(config) && catalog.IsFrozen());
        provider.Expected = runtime.CreateEntity(HostType::Virtual, action, 0, 854);
        REQUIRE(!provider.Expected.IsZero());
        REQUIRE(runtime.Step(0.25, 1).Status == StepStatus::Ok && provider.Calls == 2);
        if (deterministic)
        {
            Script(host, "", false, "assert(LF.native.internName('NewName') > 0)");
            REQUIRE(runtime.Reboot() && runtime.GetNameTable().IsFrozen());
            REQUIRE(runtime.GetNameTable().Find("Attack") == action);
            REQUIRE(runtime.GetNameTable().Find("NewName") != 0);
        }
    }
}

void TestDeterministicOverflow()
{
    Host host;
    Runtime runtime;
    Register(runtime);
    Script(host, "");
    auto config = host.Config();
    config.DeterministicExecution = true;
    config.MaxBufferBytes = 58;
    Host pinned;
    pinned.Scripts = host.Scripts;
    TrustTestSource(runtime, pinned);
    host.Scripts["@luauflow/boot.luau"] = "return 2 ^ 3";
    REQUIRE(!runtime.Boot(config));
    REQUIRE(host.Log.find("operator ^ is forbidden") != std::string::npos);
    host.Scripts = pinned.Scripts;
    REQUIRE(runtime.Boot(config));
    const auto name = runtime.GetNameTable().Find(TestName);
    REQUIRE(name == 0);
    const BufferSlice signal{reinterpret_cast<const std::uint8_t*>("0123456789abcdef"), 16};
    REQUIRE(runtime.GetInboundStaging().PushEvent(0, Core::Id::Signal, {}, signal) == BufferStatus::Ok);
    REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Ok);
    REQUIRE(runtime.GetInboundStaging().PushEvent(0, Core::Id::Signal, {}, signal,
        ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 1, 1)) == BufferStatus::Ok);
    REQUIRE(runtime.Step(0.01, 2).Status == StepStatus::Faulted);
    REQUIRE(runtime.GetStats().OverflowCount == 1);
}

void TestDeterministicSandboxCalls()
{
    for (const char* directive : {"", "--!optimize 2\n", "--!native\n"})
    {
        Host host;
        Runtime runtime;
        Register(runtime);
        Script(host, R"lua(
local function sin() return math.sin(1) end
local function random() return math.random() end
local function vectorCreate() return vector.create(1, 2, 3) end
local function foreach() return table.foreach({first = 1, second = 2}, function() end) end
assert(not pcall(sin))
assert(not pcall(random))
assert(not pcall(vectorCreate))
assert(not pcall(foreach))
assert(math.floor(3 / 2) == 1)
)lua");
        host.Scripts["@luauflow/boot.luau"].insert(0, directive);
        TrustTestSource(runtime, host);
        auto config = host.Config();
        config.DeterministicExecution = true;
        if (*directive)
        {
            REQUIRE(!runtime.Boot(config));
            REQUIRE(host.Log.find("--!native and --!optimize are forbidden") != std::string::npos);
            continue;
        }
        REQUIRE(runtime.Boot(config));
        REQUIRE(runtime.Step(0.01, 1).Status == StepStatus::Ok);
    }
}

void TestCAbi()
{
    using StopMove = gen::CoreRealtime::StopMove;
    using PlayAction = gen::CorePresentation::PlayAction;
    Host host;
    Script(host, R"lua(
local count, cursor = 0, 32
if frame == 1 then
    local entity
    decode(input, function(id, target) if id == 1 then entity = target end end)
    assert(entity)
    for i = 1, 3 do
        msg(out, cursor, playAction, playActionSize, entity)
        buffer.writeu32(out, cursor + 12, i == 2 and 52 or 51)
        cursor += 12 + playActionSize
    end
    msg(out, cursor, 0x0086, 1, entity)
    cursor += 13
    msg(out, cursor, 0x0086, 1, entity + 16777216)
    cursor += 13
    msg(out, cursor, 0x0086, 1, 0)
    cursor += 13
    msg(out, cursor, stopMove, 0, 0)
    cursor += 12
    msg(out, cursor, debugLog, debugLogSize, 0)
    cursor += 12 + debugLogSize
    count = 8
else
    local receipts = 0
    decode(input, function(id, _, b, p)
        if id == 16 then
            receipts += 1
            assert(buffer.readu32(b, p) == 52 and buffer.readu8(b, p + 6) == 0)
        end
    end)
    assert(receipts == 1)
end
)lua", false, {}, "local playAction = " + std::to_string(PlayAction::MessageId) +
    "; local playActionSize = " + std::to_string(PlayAction::WireSize) +
    "; local stopMove = " + std::to_string(StopMove::MessageId) +
    "; local debugLog = " + std::to_string(Core::DebugLog::MessageId) +
    "; local debugLogSize = " + std::to_string(Core::DebugLog::WireSize));
    auto& source = host.Scripts["@luauflow/boot.luau"];
    source.insert(source.size() - 2, ",CorePresentation={SchemaHashLo=0x831E6410,SchemaHashHi=0xAE77DAA3}"
        ",CoreRealtime={SchemaHashLo=0xE4FB1825,SchemaHashHi=0x57038C36}");
    LfRuntimeConfigC config;
    lf_runtime_config_init(&config);
    config.EnableNativeCodegen = 0;
    config.UserData = &host;
    config.ReadScript = [](void* context, const char* path, std::uint8_t** data, std::size_t* size,
                            std::uint8_t* bytecode, LfVfsFreeFn* release) -> std::int32_t {
        bool native = *bytecode != 0;
        const bool found = Host::Read(context, path, data, size, &native, release);
        *bytecode = static_cast<std::uint8_t>(native);
        return found;
    };
    auto* runtime = lf_runtime_create(&config);
    REQUIRE(runtime && lf_runtime_register_core_schemas(runtime, LF_CORE_SCHEMA_PRESENTATION | LF_CORE_SCHEMA_REALTIME) == 0);
    static_assert(sizeof(LfRuntimeQueueConfigC) == 24 && sizeof(LfRuntimeNativeMemoryStatsC) == 80);
    static_assert(sizeof(LfRuntimePerformanceConfigC) == 16);
    REQUIRE((lf_get_runtime_features() & LF_FEATURE_PERFORMANCE_CONFIG) != 0);
    LfRuntimePerformanceConfigC performance{15, 1, LF_GC_FIXED, 32};
    REQUIRE(lf_runtime_set_performance_config(runtime, nullptr) != 0);
    REQUIRE(lf_runtime_set_performance_config(runtime, &performance) != 0);
    performance.Size = sizeof(performance);
    performance.Version = 2;
    REQUIRE(lf_runtime_set_performance_config(runtime, &performance) != 0);
    performance.Version = 1;
    performance.GarbageCollection = 256;
    REQUIRE(lf_runtime_set_performance_config(runtime, &performance) != 0);
    performance.GarbageCollection = LF_GC_FIXED;
    performance.WatchdogClockInterval = 2;
    REQUIRE(lf_runtime_set_performance_config(runtime, &performance) != 0);
    performance.WatchdogClockInterval = 32;
    REQUIRE(lf_runtime_set_performance_config(runtime, &performance) == 0);
    REQUIRE((lf_get_runtime_features() & LF_FEATURE_QUEUE_CONFIG) != 0);
    REQUIRE((lf_get_runtime_features() & LF_FEATURE_NATIVE_MEMORY_STATS) != 0);
    LfRuntimeQueueConfigC queues{23, 1, 8, 0, 0, 0};
    REQUIRE(lf_runtime_set_queue_config(runtime, &queues) != 0);
    queues.Size = sizeof(queues);
    queues.Version = 2;
    REQUIRE(lf_runtime_set_queue_config(runtime, &queues) != 0);
    queues.Version = 1;
    REQUIRE(lf_runtime_set_queue_config(runtime, &queues) == 0);
    REQUIRE(lf_runtime_boot(runtime) == 0 && host.Released == 1);
    REQUIRE(lf_runtime_set_performance_config(runtime, &performance) != 0);
    REQUIRE(lf_runtime_set_queue_config(runtime, &queues) != 0);
    LfRuntimeNativeMemoryStatsC memory{};
    memory.Size = sizeof(memory);
    REQUIRE(lf_runtime_get_native_memory_stats(runtime, &memory) != 0);
    memory.Version = 1;
    REQUIRE(lf_runtime_get_native_memory_stats(runtime, &memory) == 0);
    REQUIRE(!memory.WorkerRecordBytes && memory.ControlQueueBytes && memory.VMBytes);
    const auto handle = lf_entity_create(runtime, 1, lf_intern_name(runtime, "example"), 0, 0);
    REQUIRE(handle != 0);
    LfBufferSlice slice{};
    REQUIRE(lf_outbound_view(runtime, &slice) != 0);
    REQUIRE(lf_runtime_begin_step(runtime, 0.01, 1) == 0);
    REQUIRE(lf_outbound_view(runtime, &slice) == 0 && slice.MessageCount == 8);
    REQUIRE(lf_runtime_get_native_memory_stats(runtime, &memory) != 0);
    LfActionTicketC ticket{}, unused{};
    REQUIRE(lf_acquire_action_ticket(runtime, 0, &unused) == ::LF_TICKET_INVALID && unused.Token == 0);
    REQUIRE(lf_acquire_action_ticket(runtime, 1, &ticket) == ::LF_TICKET_OK);
    REQUIRE(ticket.Handle == handle && ticket.Token == 52 && ticket.StartEpoch == 1);
    REQUIRE(lf_acquire_action_ticket(runtime, 2, &unused) == ::LF_TICKET_DUPLICATE_SKIP);
    REQUIRE(lf_acquire_action_ticket(runtime, 3, &unused) == ::LF_TICKET_NO_TICKET_VALID);
    REQUIRE(lf_acquire_action_ticket(runtime, 4, &unused) == ::LF_TICKET_INVALID);
    REQUIRE(lf_acquire_action_ticket(runtime, 5, &unused) == ::LF_TICKET_INVALID);
    REQUIRE(lf_acquire_action_ticket(runtime, 6, &unused) == ::LF_TICKET_INVALID);
    REQUIRE(lf_acquire_action_ticket(runtime, 7, &unused) == ::LF_TICKET_NO_TICKET_VALID);
    REQUIRE(lf_acquire_action_ticket(runtime, 8, &unused) == ::LF_TICKET_INVALID);
    const Core::ActionDone raw{52, 1, Core::ActionResult::Succeeded};
    REQUIRE(lf_inbound_write_raw(runtime, 0x10, handle, &raw, sizeof(raw)) != 0);
    REQUIRE(lf_submit_action_done(runtime, &ticket, 0) == 0);
    REQUIRE(lf_submit_action_done(runtime, &ticket, 0) != 0);
    lf_entity_destroy(runtime, handle, 0);
    REQUIRE(lf_acquire_action_ticket(runtime, 1, &unused) == ::LF_TICKET_INVALID);
    REQUIRE(lf_acquire_action_ticket(runtime, 3, &unused) == ::LF_TICKET_INVALID);
    lf_runtime_end_step(runtime);
#ifndef NDEBUG
    for (std::uint32_t i = 0; i < slice.Size; ++i)
        REQUIRE(slice.Data[i] == 0xDD);
#endif
    REQUIRE(lf_outbound_view(runtime, &slice) != 0 && slice.Data == nullptr);
    REQUIRE(lf_acquire_action_ticket(runtime, 0, &unused) == ::LF_TICKET_INVALID);
    unsigned callbacks = 0;
    REQUIRE(lf_runtime_step_with_callback(runtime, 0.01, 2,
        [](void* context, const LfBufferSlice* output, std::uint32_t frame) {
            REQUIRE(output->Data && output->Size == 32 && output->MessageCount == 0 && frame == 2);
            ++*static_cast<unsigned*>(context);
        }, &callbacks) == 0);
    REQUIRE(callbacks == 1 && lf_outbound_view(runtime, &slice) != 0);
    lf_runtime_destroy(runtime);
}

bool IsWordCharacter(char ch)
{
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9') || ch == '_';
}

bool SkipLongLiteral(std::string_view& source)
{
    if (!source.starts_with('['))
        return false;
    std::size_t width = 1;
    while (width < source.size() && source[width] == '=')
        ++width;
    if (width == source.size() || source[width] != '[')
        return false;
    const std::string closing = "]" + std::string(width - 1, '=') + "]";
    const auto end = source.find(closing, width + 1);
    source.remove_prefix(end == source.npos ? source.size() : end + closing.size());
    return true;
}

struct FrameworkLexer
{
    std::string_view Source;
    std::vector<unsigned> Interpolations;
};

std::string_view ReadInterpolatedText(FrameworkLexer& lexer)
{
    auto& source = lexer.Source;
    while (!source.empty())
    {
        const char ch = source.front();
        source.remove_prefix(1);
        if (ch == '`')
            break;
        if (ch == '{')
        {
            lexer.Interpolations.push_back(1);
            break;
        }
        if (ch == '\\' && !source.empty())
        {
            if (source.starts_with("u{"))
            {
                const auto end = source.find('}');
                source.remove_prefix(end == source.npos ? source.size() : end + 1);
            }
            else
                source.remove_prefix(1);
        }
    }
    return "<literal>";
}

std::string_view ReadFrameworkToken(FrameworkLexer& lexer)
{
    auto& source = lexer.Source;
    while (!source.empty())
    {
        if (source.starts_with("--"))
        {
            source.remove_prefix(2);
            if (!SkipLongLiteral(source))
            {
                const auto end = source.find_first_of("\r\n");
                source.remove_prefix(end == source.npos ? source.size() : end);
            }
            continue;
        }
        const char ch = source.front();
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '\v' || ch == '\f')
        {
            source.remove_prefix(1);
            continue;
        }
        if (SkipLongLiteral(source))
            return "<literal>";
        if (ch == '`')
        {
            source.remove_prefix(1);
            return ReadInterpolatedText(lexer);
        }
        if (!lexer.Interpolations.empty())
        {
            auto& depth = lexer.Interpolations.back();
            if (ch == '{')
                ++depth;
            else if (ch == '}' && --depth == 0)
            {
                lexer.Interpolations.pop_back();
                source.remove_prefix(1);
                return ReadInterpolatedText(lexer);
            }
        }
        if (ch == '"' || ch == '\'')
        {
            source.remove_prefix(1);
            while (!source.empty())
            {
                const char current = source.front();
                source.remove_prefix(1);
                if (current == ch)
                    break;
                if (current == '\\' && !source.empty())
                    source.remove_prefix(1);
            }
            return "<literal>";
        }
        std::size_t width = 1;
        if (IsWordCharacter(ch))
            while (width < source.size() && IsWordCharacter(source[width]))
                ++width;
        const auto token = source.substr(0, width);
        source.remove_prefix(width);
        return token;
    }
    return {};
}

bool IsOrderedFrameworkLoop(FrameworkLexer lexer)
{
    for (auto token = ReadFrameworkToken(lexer); !token.empty(); token = ReadFrameworkToken(lexer))
    {
        if (token == "=")
            return true;
        if (token != "in")
            continue;
        if (ReadFrameworkToken(lexer) != "ipairs" || ReadFrameworkToken(lexer) != "(")
            return false;
        unsigned depth = 1;
        while (depth != 0)
        {
            token = ReadFrameworkToken(lexer);
            if (token.empty())
                return false;
            if (token == "(")
                ++depth;
            else if (token == ")")
                --depth;
        }
        return ReadFrameworkToken(lexer) == "do";
    }
    return false;
}

bool ValidateFrameworkSource(std::string_view source)
{
    // The VM also parses each script. Check the framework's source subset here
    // without adding an AST library dependency to the runtime C API test.
    FrameworkLexer lexer{source, {}};
    for (auto token = ReadFrameworkToken(lexer); !token.empty(); token = ReadFrameworkToken(lexer))
    {
        if (token == "^" || token == "pairs" || token == "next")
            return false;
        if (token == "for" && !IsOrderedFrameworkLoop(lexer))
            return false;
    }
    return true;
}

void TestFrameworkCoreOnly()
{
    for (const bool deterministic : {false, true})
    {
        Host host;
        Runtime runtime;
        Register(runtime);
        LoadFrameworkScripts(host, false);
        auto config = host.Config();
        config.DeterministicExecution = deterministic;
        if (deterministic)
            REQUIRE(runtime.RegisterDeterministicScriptValidator(
                [](void*, const char*, const char* source, std::size_t size) {
                    return ValidateFrameworkSource({source, size});
                }, nullptr));
        if (!runtime.Boot(config))
        {
            std::fputs(host.Log.c_str(), stderr);
            REQUIRE(false);
        }
        REQUIRE(runtime.Step(0.125, 1).Status == StepStatus::Ok);
        REQUIRE(runtime.Step(0.25, 2).Status == StepStatus::Ok);
        if (deterministic)
            REQUIRE(runtime.GetLastFrameHash() != 0);
    }
}

void TestDeterministicFramework()
{
    Host host;
    Runtime runtime;
    Register(runtime);
    gen::CoreDeterminism::RegisterSchema(runtime.GetSchemaRegistry());
    gen::CorePresentation::RegisterSchema(runtime.GetSchemaRegistry());
    REQUIRE(runtime.RegisterScriptRoot("spec", "unused"));
    LoadFrameworkScripts(host, true);
    auto config = host.Config();
    config.EntryModule = "@spec/deterministic";
    config.DeterministicExecution = true;

    std::set<std::string, std::less<>> checked;
    REQUIRE(runtime.RegisterDeterministicScriptValidator(
        [](void* context, const char* path, const char* source, std::size_t size) {
            if (!ValidateFrameworkSource({source, size}))
                return false;
            static_cast<decltype(checked)*>(context)->emplace(path);
            return true;
        }, &checked));
    REQUIRE(ValidateFrameworkSource("return `^ for k in next(t) {1}`"));
    for (const auto* rejected : {
        "for key in { key = 1 } do end",
        "for key in --[[ comment ]] pairs({}) do end",
        "for key in next, {} do end",
        "for key in ipairs({}), nil do end",
        "local n = 2; n ^= 3",
        "return 2 ^ 3",
        "return `{2 ^ 3}`",
    })
    {
        host.Scripts["@spec/deterministic.luau"] = rejected;
        REQUIRE(!runtime.Boot(config));
        REQUIRE(host.Log.find("@spec/deterministic.luau:1:") != std::string::npos);
        REQUIRE(checked.empty());
        host.Log.clear();
    }

    host.Scripts["@spec/deterministic.luau"] = R"lua(
-- for key in t do error("^") end
assert([=[^ for k in next(t)]=] == "^ for k in next(t)")
local Actions = require("@luauflow/actions")
local Test = require("@luauflow/test")
local P = require("@luauflow/presentation")
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local boot = require("@luauflow/boot")
assert(boot.modules.Core and boot.modules.CoreDeterminism and boot.modules.CorePresentation)
local name = LF.name("DeterministicFramework")
-- This fixture validates every framework source, including the on-demand compiler.
local Core = require("@luauflow-gen/Core.buffer.gen")
local echo = HFSM.map(Core.Id.Signal, Core.Id.EmitSignal, {Name="Name", Param="Param", Other="Other"})
HFSM.register(name, HFSM.define({
    name = "DeterministicFramework",
    initial = "Root",
    stateNames = { "Root", "Done" },
    blackboard = { stance = 5 }, blackboardFields = { "stance" },
    states = {
        Root = {
            initial = "Idle", childNames = { "Idle" },
            children = {
                Idle = {
                    on = { Ready = "Done", Signal = echo }, eventNames = { "Ready", "Signal" },
                    enter = function(ctx) HFSM.post(ctx, "Ready", { value = 1 }, { "value" }) end,
                },
            },
        },
        Done = { enter = function(ctx) P.setStance(ctx, ctx.bb.stance) end },
    },
}))
assert(Actions.waitFrames and Test.equal)
return boot
)lua";
    if (!runtime.Boot(config))
    {
        std::fputs(host.Log.c_str(), stderr);
        REQUIRE(false);
    }
    for (const auto& [path, source] : host.Scripts)
    {
        if (path.starts_with("@luauflow/"))
            REQUIRE(checked.contains(path));
    }
    REQUIRE(checked.contains("@luauflow-gen/Core.buffer.gen.luau"));
    REQUIRE(checked.contains("@luauflow-gen/CoreDeterminism.buffer.gen.luau"));
    REQUIRE(checked.contains("@luauflow-gen/CorePresentation.buffer.gen.luau"));
    REQUIRE(!runtime.CreateEntity(
        HostType::Virtual, runtime.GetNameTable().Find("DeterministicFramework"), 0, 0).IsZero());
    const auto frame = runtime.BeginStep(0.125, 1);
    REQUIRE(frame.Status == StepStatus::Ok && frame.MessageCount == 1);
    const auto outbound = runtime.GetOutboundView();
    const auto message = ReadUnaligned<MessageHeader>(outbound.Data + sizeof(FrameHeader));
    REQUIRE(message.MessageId == gen::CorePresentation::SetSyncedState::MessageId);
    const auto value = ReadUnaligned<gen::CorePresentation::SetSyncedState>(
        outbound.Data + sizeof(FrameHeader) + sizeof(MessageHeader));
    REQUIRE(value.Stance == 5);
    runtime.EndStep();
    REQUIRE(runtime.GetLastFrameHash() != 0);
    REQUIRE(runtime.Step(0.25, 2).Status == StepStatus::Ok);
}

void TestFrameworkFramesWrap()
{
    Host host;
    Runtime runtime;
    Register(runtime);
    LoadFrameworkScripts(host, false);
    REQUIRE(runtime.RegisterScriptRoot("spec", "unused"));
    host.Scripts["@spec/wrap.luau"] = R"lua(
local boot = require("@luauflow/boot")
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Scheduler = require("@luauflow/scheduler")
HFSM.register(LF.name("WaitThroughWrap"), HFSM.define({
    name = "WaitThroughWrap", initial = "Waiting", stateNames = { "Waiting" },
    states = { Waiting = { run = function(ctx)
        assert(LF.frame() == 4294967295)
        Scheduler.waitFrames(ctx, 1)
        assert(LF.frame() == 0 and LF.requestDespawn(ctx, 7))
        Scheduler.waitFrames(ctx, 2)
        assert(LF.frame() == 10 and LF.requestDespawn(ctx, 8))
    end } },
}))
return boot
)lua";
    auto config = host.Config();
    config.EntryModule = "@spec/wrap";
    REQUIRE(runtime.Boot(config));
    REQUIRE(!runtime.CreateEntity(HostType::Virtual, runtime.GetNameTable().Find("WaitThroughWrap"), 0, 0).IsZero());

    const auto expectFrame = [&](std::uint32_t index, std::uint32_t count, std::uint8_t reason = 0) {
        const auto result = runtime.BeginStep(0.125, index);
        REQUIRE(result.Status == StepStatus::Ok && result.MessageCount == count);
        const auto outbound = runtime.GetOutboundView();
        REQUIRE(ReadUnaligned<FrameHeader>(outbound.Data).FrameIndex == index);
        if (count != 0)
        {
            const auto message = ReadUnaligned<MessageHeader>(outbound.Data + sizeof(FrameHeader));
            REQUIRE(message.MessageId == Core::RequestDespawn::MessageId);
            const auto payload = ReadUnaligned<Core::RequestDespawn>(
                outbound.Data + sizeof(FrameHeader) + sizeof(MessageHeader));
            REQUIRE(payload.Reason == reason);
        }
        runtime.EndStep();
    };

    constexpr auto last = (std::numeric_limits<std::uint32_t>::max)();
    expectFrame(last, 0);
    REQUIRE(runtime.BeginStep(0.125, last).Status == StepStatus::InvalidArgument);
    REQUIRE(runtime.BeginStep(0.125, last - 1).Status == StepStatus::InvalidArgument);
    expectFrame(0, 1, 7);
    REQUIRE(runtime.BeginStep(0.125, 0x80000000u).Status == StepStatus::InvalidArgument);
    expectFrame(9, 0);
    expectFrame(10, 1, 8);
}

void TestFrameworkSpecsAndFrames()
{
    Host host;
    ActionCatalog catalog;
    Runtime runtime;
    Register(runtime);
    gen::CoreRealtime::RegisterSchema(runtime.GetSchemaRegistry());
    gen::CorePresentation::RegisterSchema(runtime.GetSchemaRegistry());
    REQUIRE(runtime.RegisterScriptRoot("spec", "unused"));
    LoadFrameworkScripts(host, true);
    host.Scripts["@spec/entry.luau"] = R"lua(
local spec = require("@spec/core_framework.spec")
assert(spec.run() == 14)
spec.installRuntime()
local LF = require("@luauflow/core")
require("@luauflow/step").onPostStep(function()
    if LF.frame() == 81 then
        error("framework frame failure")
    end
end)
return require("@luauflow/boot")
)lua";
    auto config = host.Config();
    config.EntryModule = "@spec/entry";
    config.InitialOutboundBytes = 32;
    config.MaxBufferBytes = 1024;
    config.EnableNativeCodegen = true;
    const auto action = runtime.InternName("FrameworkRuntimeAction");
    REQUIRE(catalog.Register({action, 9, 500}, "FrameworkRuntimeAction"));
    config.ActionCatalog = &catalog;
    if (!runtime.Boot(config))
    {
        std::fputs(host.Log.c_str(), stderr);
        REQUIRE(false);
    }

    const auto entity = runtime.CreateEntity(HostType::Actor, runtime.InternName("FrameworkRuntime"), 0, 0);
    REQUIRE(!entity.IsZero());
    const auto step = [&](std::uint32_t frame, std::uint32_t expectedCount) {
        const auto result = runtime.BeginStep(0.125, frame);
        if (result.Status != StepStatus::Ok || result.MessageCount != expectedCount)
            std::fputs(host.Log.c_str(), stderr);
        REQUIRE(result.Status == StepStatus::Ok && result.MessageCount == expectedCount);
    };
    const auto expectMessages = [&](std::uint16_t first, std::uint16_t second) {
        auto offset = sizeof(FrameHeader);
        const auto outbound = runtime.GetOutboundView();
        for (const auto id : {first, second})
        {
            const auto header = ReadUnaligned<MessageHeader>(outbound.Data + offset);
            REQUIRE(header.MessageId == id);
            offset += sizeof(MessageHeader) + header.PayloadSize;
        }
        REQUIRE(offset == outbound.Size);
    };
    step(1, 2);
    expectMessages(gen::CoreRealtime::MoveTo::MessageId, gen::CorePresentation::SetSyncedState::MessageId);
    REQUIRE(runtime.GetOutboundCapacity() > config.InitialOutboundBytes);
    ActionTicket old;
    REQUIRE(runtime.AcquireActionTicket(0, old) == lf::LF_TICKET_OK);
    REQUIRE(old.Token == 1 && old.StartEpoch == 1);
    runtime.EndStep();

    Handle intermediate, final;
    std::uint16_t epoch = 0;
    ActionTicket ticket;
    bool issued = false;
    REQUIRE(runtime.Rebind(entity, HostType::Mass, 0, Core::MigrationHandoffPolicy::Reemit,
        intermediate, epoch, ticket, issued) && !issued);
    REQUIRE(runtime.Rebind(intermediate, HostType::Virtual, 0, Core::MigrationHandoffPolicy::ContinueExisting,
        final, epoch, ticket, issued) && !issued && epoch == 3);
    REQUIRE(runtime.SubmitActionDone(old, Core::ActionResult::Succeeded) == BufferStatus::InvalidTicket);
    step(2, 2);
    expectMessages(gen::CoreRealtime::MoveTo::MessageId, gen::CorePresentation::SetSyncedState::MessageId);
    REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_OK);
    REQUIRE(ticket.Handle == final && ticket.Token == old.Token && ticket.StartEpoch == epoch);
    runtime.EndStep();

    REQUIRE(runtime.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == BufferStatus::Ok);
    step(3, 2);
    expectMessages(gen::CorePresentation::PlayAction::MessageId, gen::CorePresentation::SetSyncedState::MessageId);
    constexpr auto payloadOffset = sizeof(FrameHeader) + sizeof(MessageHeader);
    const auto play = ReadUnaligned<gen::CorePresentation::PlayAction>(runtime.GetOutboundView().Data + payloadOffset);
    REQUIRE(play.Action == action && play.PlayRateMilli == 1250);
    REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_OK && ticket.Token == 2);
    runtime.EndStep();

    REQUIRE(runtime.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == BufferStatus::Ok);
    step(4, 2);
    expectMessages(Core::EmitSignal::MessageId, gen::CorePresentation::SetSyncedState::MessageId);
    const auto output = runtime.GetOutboundView();
    const auto signal = ReadUnaligned<Core::EmitSignal>(output.Data + payloadOffset);
    const auto mirror = ReadUnaligned<gen::CorePresentation::SetSyncedState>(
        output.Data + payloadOffset + Core::EmitSignal::WireSize + sizeof(MessageHeader));
    REQUIRE(signal.Name == runtime.InternName("FrameworkRuntimeDone") && signal.Param == 3);
    REQUIRE(mirror.ActionId == 0 && mirror.ActionCounter == 1);
    runtime.EndStep();
    REQUIRE(runtime.DestroyEntity(final, 0));
    step(5, 0);
    runtime.EndStep();

    const auto repeat = runtime.CreateEntity(HostType::Actor, runtime.InternName("FrameworkRuntimeRepeat"), 0, 0);
    REQUIRE(!repeat.IsZero());
    constexpr std::uint32_t firstMeasured = 17;
    constexpr std::uint32_t lastMeasured = 80;
    std::uint64_t allocatedBefore = 0;
    for (std::uint32_t frame = 6; frame <= lastMeasured; ++frame)
    {
        if (frame == firstMeasured)
            allocatedBefore = runtime.GetStats().AllocatedBytes;
        if (frame != 6)
            REQUIRE(runtime.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == BufferStatus::Ok);
        step(frame, 2);
        expectMessages(gen::CoreRealtime::MoveToEntity::MessageId, gen::CorePresentation::SetSyncedState::MessageId);
        REQUIRE(runtime.AcquireActionTicket(0, ticket) == lf::LF_TICKET_OK);
        runtime.EndStep();
    }
    constexpr auto measuredFrames = lastMeasured - firstMeasured + 1;
    const auto allocated = runtime.GetStats().AllocatedBytes - allocatedBefore;
    REQUIRE(allocated < std::uint64_t{measuredFrames} * 1024);
    std::printf("WP-6 steady-state VM allocation: %llu bytes over %u frames\n",
        static_cast<unsigned long long>(allocated), measuredFrames);

    REQUIRE(runtime.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == BufferStatus::Ok);
    REQUIRE(runtime.BeginStep(0.125, 81).Status == StepStatus::Faulted);
    REQUIRE(runtime.GetOutboundView().Data == nullptr);
    REQUIRE(host.Log.find("framework frame failure") != std::string::npos);
}
}

int main()
{
    TestBootAndFrames();
    TestFrameFailures();
    TestFailedModuleCache();
    TestControlQueueOom();
    TestOom();
    TestRejectionAndPayload();
    TestExternalTicketHandoff();
    TestResumeDebugStep();
    TestMigration();
    TestBackloggedMigration();
    TestUndispatchedMigration();
    TestDispatchRejectionAfterRebind();
    TestQueries();
    TestDeterministicOverflow();
    TestDeterministicSandboxCalls();
    TestCAbi();
    TestFrameworkCoreOnly();
    TestDeterministicFramework();
    TestFrameworkFramesWrap();
    TestFrameworkSpecsAndFrames();
}

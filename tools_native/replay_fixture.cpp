// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "replay_fixture.hpp"

#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "../src/determinism/wire_io.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace replay_fixture
{
namespace
{
using namespace lf;
using namespace lf::det;
namespace Core = gen::Core;
constexpr std::uint32_t FixedDtMs = 50;
constexpr auto MatchSeed = 0x92D6EADDE93541B7ull;
constexpr char EntryPath[] = "@luauflow/replay-fixture.luau";
constexpr char StatePath[] = "@luauflow/replay-state.luau";
constexpr Handle EntityHandle(std::uint32_t slot, std::uint32_t generation = 1)
{
    return Handle{(std::uint64_t{generation} << 24) | slot}.WithHostType(HostType::Virtual);
}
constexpr auto InjectionTarget = EntityHandle(1);

constexpr std::string_view EntrySource = R"lua(
local boot = require('@luauflow/boot')
local LF = require('@luauflow/core')
local Core = require('@luauflow-gen/Core.buffer.gen')
local Movement = require('@luauflow-gen/CoreDeterminism.buffer.gen')
local Presentation = require('@luauflow-gen/CorePresentation.buffer.gen')
local Wire = require('@luauflow/wire')
local Fx = require('@luauflow/det/fx')
local Ordered = require('@luauflow/det/ordered')
local Entity = require('@luauflow/entity')
local HFSM = require('@luauflow/hfsm')
local Scheduler = require('@luauflow/scheduler')
local Step = require('@luauflow/step')
local restart = require('@luauflow/replay-state')
local det = assert(LF.det)
local attack = LF.name('Attack')
local react = LF.name('HitReact')
local tickSignal = LF.name('ReplayTick')
local resultSignal = LF.name('ReplayResult')
local entities = Ordered.new()
local anchor = 0

local function move(ctx, token, x, y)
    return Movement.write_MoveToFixed(Wire.out, ctx.id, token, x, y, 0, 15, 3)
end
local function follow(ctx, token)
    return Movement.write_MoveToEntityFixed(Wire.out, ctx.id, token, anchor, 30, 5)
end
local function play(ctx, token, action, rate)
    return Presentation.write_PlayAction(Wire.out, ctx.id, token, action, rate)
end
local function onDone(ctx, result)
    assert(Core.write_EmitSignal(Wire.out, ctx.id, resultSignal, result * 10000 + ctx._nextToken % 10000, 0))
    ctx.bb.ready = det.frame() + 1
end
local function start(ctx)
    local decision = det.randRange(0, 2, ctx.id)
    local started
    ctx.bb.ready = 0
    if decision == 0 or (decision == 1 and ctx.id == anchor) then
        local angle = det.randRange(-Fx.PI, Fx.PI, ctx.id)
        local distance = det.randRange(1000, 32000, ctx.id)
        started = Scheduler.startAction(ctx, move, nil, onDone,
            Fx.mul(Fx.cos(angle), distance), Fx.mul(Fx.sin(angle), distance))
    elseif decision == 1 then
        started = Scheduler.startAction(ctx, follow, nil, onDone)
    else
        local action = if det.randRange(0, 1, ctx.id) == 0 then attack else react
        started = Scheduler.startAction(ctx, play, nil, onDone, action, det.randRange(700, 1600, ctx.id))
    end
    if not started then
        onDone(ctx, Core.ActionResult.Failed)
    end
end
local function onSignal(ctx, ev)
    if ev.Name == tickSignal then
        ctx.bb.input = (ctx.bb.input + ev.Param) % 1048576
    end
end
local machine = HFSM.define({
    name = 'ReplayEntity', initial = 'Active', stateNames = { 'Active' },
    blackboard = { input = 0, ready = 1 }, blackboardFields = { 'input', 'ready' },
    states = { Active = { on = { Signal = onSignal }, eventNames = { 'Signal' } } },
})
HFSM.register(LF.name('ReplayEntity'), machine)
Entity.onSpawn(function(ctx)
    Ordered.set(entities, ctx.id, ctx)
    if anchor == 0 then anchor = ctx.id end
end)
Entity.onDespawn(function(ctx)
    Ordered.delete(entities, ctx.id)
end)
local function restoredAction()
    return true -- The native simulation already owns the command.
end
for _, saved in ipairs(restart) do
    local id, token, ready, input = saved[1], saved[2], saved[3], saved[4]
    local ctx = Entity.create(id, id, 3, 1, machine, 0, 0)
    HFSM.spawn(ctx)
    ctx.bb.input, ctx.bb.ready, ctx._nextToken = input, ready, token
    if ready == 0 then
        ctx._nextToken = token - 1
        assert(Scheduler.startAction(ctx, restoredAction, nil, onDone))
    end
end
Step.onPostStep(function()
    local frame = det.frame()
    for _, ctx in Ordered.iter(entities) do
        if ctx.bb.ready > 0 and ctx.bb.ready <= frame then
            start(ctx)
        end
    end
    local noise = det.randRange(-100000, 100000)
    for id, ctx in Ordered.iter(entities) do
        local sample = det.randRange(-20000, 20000, id)
        local phase = (frame * 11 + sample) % 62832
        local value = Fx.sub(Fx.sin(phase), Fx.cos(Fx.atan2(sample, noise)))
        assert(Core.write_EmitSignal(Wire.out, id, tickSignal, ctx.bb.input + value + noise, 0))
        -- Fixture snapshot fields are carried outside the hashed Outbound sequence.
        assert(Core.write_DebugStateChanged(Wire.out, id, ctx._nextToken, ctx.bb.ready, ctx.bb.input))
    end
end)
return boot
)lua";

struct Fixture
{
    std::map<std::string, std::string, std::less<>> Sources;
    std::string Diagnostic;
    ActionCatalog Catalog;
    Runtime Vm;
    ReplayHeader Header;

    bool ReadSource(const std::filesystem::path& path, std::string alias)
    {
        std::ifstream stream(path, std::ios::binary);
        if (!stream)
        {
            Diagnostic = "Cannot read fixture script " + path.string();
            return false;
        }
        std::string source;
        char ch = 0;
        while (stream.get(ch))
        {
            if (ch == '\r' && stream.peek() == '\n')
                continue;
            source.push_back(ch);
        }
        if (stream.bad())
            return false;
        Sources.emplace(std::move(alias), std::move(source));
        return true;
    }

    bool Boot(std::string_view startupState, RuntimeQueueConfig queues)
    {
        const auto scripts = std::filesystem::path(__FILE__).parent_path().parent_path() / "Scripts";
        for (const std::string_view dir : {"", "det"})
        {
            std::error_code ec;
            auto it = std::filesystem::directory_iterator(scripts / "LuauFlow" / dir, ec);
            for (; !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
                if (it->path().extension() == ".luau")
                {
                    const auto root = dir.empty() ? "@luauflow/" : "@luauflow/det/";
                    if (!ReadSource(it->path(), root + it->path().filename().string()))
                        return false;
                }
            if (ec)
            {
                Diagnostic = "Cannot enumerate LuauFlow scripts: " + ec.message();
                return false;
            }
        }
        Sources.emplace(EntryPath, EntrySource);
        Sources.emplace(StatePath, startupState);
        auto& schemas = Vm.GetSchemaRegistry();
        Core::RegisterSchema(schemas);
        gen::CoreDeterminism::RegisterSchema(schemas);
        gen::CorePresentation::RegisterSchema(schemas);
        if (!Catalog.Register({Vm.InternName("Attack"), 1, 600}, "Attack") ||
            !Catalog.Register({Vm.InternName("HitReact"), 2, 350}, "HitReact"))
            return false;
        for (const auto* module : {"Core", "CoreDeterminism", "CorePresentation"})
        {
            const auto filename = std::string(module) + ".buffer.gen.luau";
            if (!ReadSource(scripts / "Generated" / filename, "@luauflow-gen/" + filename))
                return false;
        }

        RuntimeConfig config;
        config.QueueConfig = queues;
        config.DeterministicExecution = true;
        config.EnableCoreDeterministicSim = true;
        config.EntryModule = "@luauflow/replay-fixture";
        config.MatchSeed = MatchSeed;
        config.MaxDeterministicInstructions = 1000000;
        config.ActionCatalog = &Catalog;
        config.UserData = this;
        config.ReadScript = [](void* context, const char* path, std::uint8_t** bytes, std::size_t* size,
                                bool* bytecode, VfsFreeFn* release) {
            const auto& sources = static_cast<Fixture*>(context)->Sources;
            const auto found = sources.find(path);
            if (found == sources.end())
                return false;
            *size = found->second.size();
            *bytes = static_cast<std::uint8_t*>(std::malloc(*size));
            if (!*bytes)
                return false;
            std::memcpy(*bytes, found->second.data(), *size);
            *bytecode = false;
            *release = [](void*, std::uint8_t* data) { std::free(data); };
            return true;
        };
        config.Log = [](void* context, LogLevel level, const char* message) {
            if (level >= LogLevel::Warning)
            {
                auto& diagnostic = static_cast<Fixture*>(context)->Diagnostic;
                if (!diagnostic.empty())
                    diagnostic += '\n';
                diagnostic += message;
            }
        };
        if (!Vm.Boot(config))
            return false;

        Header.RuntimeVersion = GetCoreVersion();
        Header.PolicyHash = Vm.GetPolicyHash();
        Header.ScriptBundleHash = Fnv1a64Offset;
        for (const auto& [path, source] : Sources)
        {
            if (path == StatePath)
                continue; // Checkpoint data is validated separately from the script bundle.
            Header.ScriptBundleHash = Fnv1a64U32LE(Header.ScriptBundleHash, static_cast<std::uint32_t>(path.size()));
            Header.ScriptBundleHash = Fnv1a64(path, Header.ScriptBundleHash);
            Header.ScriptBundleHash = Fnv1a64U32LE(Header.ScriptBundleHash, static_cast<std::uint32_t>(source.size()));
            Header.ScriptBundleHash = Fnv1a64(source, Header.ScriptBundleHash);
        }
        for (std::size_t i = 0; i < schemas.GetModuleCount(); ++i)
            Header.EnabledModules.emplace_back(schemas.GetModule(i).Name);
        std::sort(Header.EnabledModules.begin(), Header.EnabledModules.end());
        Header.CombinedSchemaHash = schemas.GetCombinedHash();
        Header.ActionCatalogHash = Catalog.ComputeHash();
        Header.MatchSeed = MatchSeed;
        Header.FixedDtMs = FixedDtMs;
        return true;
    }
};

template<class T>
ReplayInput Input(Handle target, T payload, ProducerKey producer = {})
{
    ReplayInput input{T::MessageId, target, producer, std::vector<std::uint8_t>(T::WireSize)};
    std::memcpy(input.Payload.data(), &payload, T::WireSize);
    return input;
}

std::vector<ReplayInput> FrameInputs(const Fixture& fixture, std::uint32_t frame)
{
    const auto script = fixture.Vm.GetNameTable().Find("ReplayEntity");
    std::vector<ReplayInput> inputs;
    if (frame == 1)
        for (std::uint32_t slot = 0; slot < 4; ++slot)
            inputs.push_back(Input(EntityHandle(slot), Core::EntitySpawned{script, 0, 341 + slot * 31, 1}));
    const auto cycle = frame / 137;
    if (cycle != 0 && frame % 137 == 0)
        inputs.push_back(Input(EntityHandle(3, cycle), Core::EntityDespawned{0}));
    if (cycle != 0 && frame % 137 == 1)
        inputs.push_back(Input(EntityHandle(3, cycle + 1), Core::EntitySpawned{script, 0, cycle * 5123, 1}));
    const auto signal = fixture.Vm.GetNameTable().Find("ReplayTick");
    inputs.push_back(Input(InjectionTarget, Core::Signal{signal, static_cast<std::int32_t>(frame % 8192), {}},
        ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 0, 1)));
    return inputs;
}

bool Begin(Fixture& fixture, const ReplayFrame& frame, std::span<const ReplayInput> inputs, std::string& error)
{
    if (!ApplyReplayInputs(fixture.Vm, inputs, error))
        return false;
    if (fixture.Vm.BeginStep(FixedDtMs / 1000.0, frame.FrameIndex).Status == StepStatus::Ok)
        return true;
    error = "Step failed at FrameIndex=" + std::to_string(frame.FrameIndex) + ": " + fixture.Diagnostic;
    return false;
}

std::vector<std::uint8_t> ReadFixtureState(std::span<const std::uint8_t> bytes)
{
    detail::Writer script;
    for (std::size_t offset = sizeof(FrameHeader); offset < bytes.size();)
    {
        const auto header = ReadUnaligned<MessageHeader>(bytes.data() + offset);
        offset += sizeof(MessageHeader);
        if (header.MessageId == Core::Id::DebugStateChanged)
        {
            const auto state = ReadUnaligned<Core::DebugStateChanged>(bytes.data() + offset);
            script.Put(header.GetTarget().GetEntityId());
            script.Put(state.From);
            script.Put(state.To);
            script.Put(state.Event);
        }
        offset += header.PayloadSize;
    }
    return std::move(script.Bytes);
}

bool MakeStartupState(std::span<const std::uint8_t> script, std::uint32_t frame, std::string& source)
{
    detail::Reader reader(script);
    std::uint64_t previous = 0, id = 0;
    std::uint32_t token = 0, ready = 0, input = 0;
    source = "return {";
    while (!reader.Rest.empty())
    {
        if (!reader.Get(id) || id <= previous || id > Handle::EntityIdMask ||
            !reader.Get(token) || token == 0 || !reader.Get(ready) ||
            (ready != 0 && ready - 1 != frame) || !reader.Get(input) || input >= 1048576)
            return false;
        source += "{" + std::to_string(id) + "," + std::to_string(token) + "," +
            std::to_string(ready) + "," + std::to_string(input) + "},";
        previous = id;
    }
    source += "}";
    return true;
}

bool CheckFrames(std::span<const ReplayFrame> frames, const Runtime& vm, std::string& error)
{
    const auto first = frames.size() > 1024 ? frames.size() - 1024 : 0;
    for (std::size_t i = first; i < frames.size(); ++i)
    {
        std::uint64_t hash = 0;
        if (!vm.GetFrameHash(frames[i].FrameIndex, hash) || hash != frames[i].ExpectedFrameHash)
        {
            error = "Frame hash missing from history or incorrect";
            return false;
        }
    }
    std::uint64_t unused = 0;
    if (first != 0 && vm.GetFrameHash(frames[first - 1].FrameIndex, unused))
    {
        error = "Expired frame hash still in history";
        return false;
    }
    return true;
}
}

bool Generate(std::uint32_t frames, ReplayRecording& recording, std::string& error, std::uint32_t checkpointInterval,
    RuntimeQueueConfig queues)
{
    Fixture fixture;
    if (!fixture.Boot("return {}", queues))
    {
        error = "Fixture Boot failed: " + fixture.Diagnostic;
        return false;
    }
    ReplayRecording generated;
    generated.Header = fixture.Header;
    generated.Header.CheckpointInterval = checkpointInterval;
    for (std::uint32_t i = 0; i < frames; ++i)
    {
        ReplayFrame frame;
        frame.FrameIndex = i + 1;
        frame.Inputs = FrameInputs(fixture, frame.FrameIndex);
        if (!Begin(fixture, frame, frame.Inputs, error))
            return false;
        const auto inbound = fixture.Vm.GetInboundView();
        frame.Inbound.assign(inbound.Data, inbound.Data + inbound.Size);
        const auto outbound = fixture.Vm.GetOutboundView();
        frame.Outbound.assign(outbound.Data, outbound.Data + outbound.Size);
        frame.ExpectedFrameHash = fixture.Vm.GetLastFrameHash();
        fixture.Vm.EndStep();
        if (fixture.Vm.GetState() != RuntimeState::Running || !ValidateReplayFrame(frame, fixture.Vm.GetSchemaRegistry(), error))
            return false;
        if (checkpointInterval != 0 && frame.FrameIndex % checkpointInterval == 0)
        {
            frame.Checkpoint = CaptureRestartCheckpoint(fixture.Vm, frame.FrameIndex, ReadFixtureState(frame.Outbound));
            if (frame.Checkpoint.empty())
            {
                error = "Could not capture checkpoint at FrameIndex=" + std::to_string(frame.FrameIndex);
                return false;
            }
        }
        generated.Frames.push_back(std::move(frame));
    }
    if (!CheckFrames(generated.Frames, fixture.Vm, error))
        return false;
    recording = std::move(generated);
    return true;
}

VerifyStatus Verify(const ReplayRecording& recording, std::uint32_t injectFrame,
    std::vector<std::uint64_t>& hashes, std::string& dump, std::string& error,
    std::uint32_t fromCheckpoint, std::uint32_t throughFrame, RuntimeQueueConfig queues)
{
    hashes.clear();
    dump.clear();
    const auto end = throughFrame == 0 ? recording.Frames.size() : throughFrame;
    if (end > recording.Frames.size() || fromCheckpoint >= end ||
        (injectFrame != 0 && (injectFrame <= fromCheckpoint || injectFrame > end)))
    {
        error = "Invalid replay range or injection frame";
        return VerifyStatus::InvalidRecording;
    }
    const ReplayFrame* checkpoint = nullptr;
    std::string startupState = "return {}";
    if (fromCheckpoint != 0)
    {
        checkpoint = &recording.Frames[fromCheckpoint - 1];
        std::span<const std::uint8_t> script;
        if (checkpoint->FrameIndex != fromCheckpoint || recording.Header.CheckpointInterval == 0 ||
            fromCheckpoint % recording.Header.CheckpointInterval != 0 ||
            !ReadRestartScriptState(fromCheckpoint, checkpoint->ExpectedFrameHash, checkpoint->Checkpoint, script, recording.Header.PolicyHash) ||
            !MakeStartupState(script, fromCheckpoint, startupState))
        {
            error = "Invalid restart checkpoint at FrameIndex=" + std::to_string(fromCheckpoint);
            return VerifyStatus::InvalidRecording;
        }
    }
    Fixture fixture;
    if (!fixture.Boot(startupState, queues))
    {
        error = "Fixture Boot failed: " + fixture.Diagnostic;
        return VerifyStatus::InvalidRecording;
    }
    if (!ValidateReplayHeader(recording.Header, fixture.Header, error))
        return VerifyStatus::InvalidRecording;
    if (checkpoint &&
        (!ValidateReplayFrame(*checkpoint, fixture.Vm.GetSchemaRegistry(), error) ||
            !RestoreRestartCheckpoint(fixture.Vm, fromCheckpoint, checkpoint->ExpectedFrameHash, checkpoint->Checkpoint)))
    {
        error = "Could not restore checkpoint at FrameIndex=" + std::to_string(fromCheckpoint);
        return VerifyStatus::InvalidRecording;
    }
    const auto frames = std::span{recording.Frames}.subspan(fromCheckpoint, end - fromCheckpoint);
    auto expectedIndex = fromCheckpoint;
    for (const auto& frame : frames)
    {
        if (frame.FrameIndex != ++expectedIndex)
        {
            error = "Replay frame indices must be consecutive from 1";
            return VerifyStatus::InvalidRecording;
        }
        if (!ValidateReplayFrame(frame, fixture.Vm.GetSchemaRegistry(), error))
            return VerifyStatus::InvalidRecording;
        std::vector<ReplayInput> injected;
        std::span<const ReplayInput> inputs = frame.Inputs;
        if (frame.FrameIndex == injectFrame)
        {
            injected = frame.Inputs;
            const auto found = std::find_if(injected.begin(), injected.end(), [](const auto& input) {
                return input.Target == InjectionTarget && input.MessageId == Core::Signal::MessageId &&
                    input.Payload.size() == Core::Signal::WireSize;
            });
            if (found == injected.end())
            {
                error = "Injection target Signal missing";
                return VerifyStatus::InvalidRecording;
            }
            // Toggle a bit in Signal.Param. The script carries this value into its output for the same frame.
            found->Payload[offsetof(Core::Signal, Param)] ^= 1;
            inputs = injected;
        }
        if (!Begin(fixture, frame, inputs, error))
            return VerifyStatus::InvalidRecording;
        const auto actualHash = fixture.Vm.GetLastFrameHash();
        hashes.push_back(actualHash);
        const auto inbound = fixture.Vm.GetInboundView();
        const bool sameInput = std::ranges::equal(frame.Inbound, std::span{inbound.Data, inbound.Size});
        if (actualHash != frame.ExpectedFrameHash || !sameInput)
        {
            dump = DumpDesync(frame, actualHash, inbound, fixture.Vm.GetOutboundView(), fixture.Vm);
            error = "Divergence at FrameIndex=" + std::to_string(frame.FrameIndex);
            fixture.Vm.EndStep();
            return VerifyStatus::Desync;
        }
        std::vector<std::uint8_t> script;
        if (!frame.Checkpoint.empty())
        {
            const auto outbound = fixture.Vm.GetOutboundView();
            script = ReadFixtureState({outbound.Data, outbound.Size});
        }
        fixture.Vm.EndStep();
        const auto interval = recording.Header.CheckpointInterval;
        if (!frame.Checkpoint.empty() && (interval == 0 || frame.FrameIndex % interval != 0 ||
            CaptureRestartCheckpoint(fixture.Vm, frame.FrameIndex, script) != frame.Checkpoint))
        {
            error = "Checkpoint mismatch at FrameIndex=" + std::to_string(frame.FrameIndex);
            return VerifyStatus::InvalidRecording;
        }
        if (fixture.Vm.GetState() != RuntimeState::Running)
        {
            error = "Runtime faulted: " + fixture.Diagnostic;
            return VerifyStatus::InvalidRecording;
        }
    }
    return CheckFrames(frames, fixture.Vm, error) ? VerifyStatus::Ok : VerifyStatus::InvalidRecording;
}
}

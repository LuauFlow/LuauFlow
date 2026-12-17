// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "runtime_test_support.hpp"
#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"

#include <vector>

namespace acceptance
{
using namespace lf;
using namespace runtime_test;
namespace Det = gen::CoreDeterminism;
namespace Presentation = gen::CorePresentation;
namespace Realtime = gen::CoreRealtime;
using Result = Core::ActionResult;
using Handoff = Core::MigrationHandoffPolicy;

inline constexpr std::string_view Entry = "@acceptance/entry.luau";

struct World
{
    Host Vfs;
    Runtime Vm;
    RuntimeConfig Config = Vfs.Config();
    std::uint32_t Frame = 0;
    double LogicDt = 1.0 / 60.0;

    explicit World(bool optional = false, bool loadFramework = true)
    {
        Core::RegisterSchema(Vm.GetSchemaRegistry());
        if (loadFramework)
            LoadFrameworkScripts(Vfs, optional);
        REQUIRE(Vm.RegisterScriptRoot("acceptance", "."));
        Config.EntryModule = "@acceptance/entry";
    }

    void SetEntry(std::string_view code)
    {
        Vfs.Scripts[std::string(Entry)] = "local boot = require('@luauflow/boot')\n" +
            std::string(code) + "\nreturn boot\n";
    }

    void SetFixture(std::string_view file)
    {
        SetEntry(ReadTextFile(std::filesystem::path(__FILE__).parent_path() / "fixtures" / file));
    }

    void EnableDeterministicExecution()
    {
        Config.DeterministicExecution = true;
        LogicDt = 0.05;
        // Exercise a host policy that permits only this test's pinned fixture sources.
        REQUIRE(Vm.RegisterDeterministicScriptValidator(
            [](void* context, const char* path, const char* source, std::size_t size) {
                const auto& scripts = static_cast<const Host*>(context)->Scripts;
                const auto found = scripts.find(path);
                return found != scripts.end() && found->second == std::string_view(source, size);
            }, &Vfs));
    }

    void Boot()
    {
        if (!Vm.Boot(Config))
        {
            std::fputs(Vfs.Log.c_str(), stderr);
            REQUIRE(false);
        }
    }

    Handle Spawn(std::string_view machine, std::uint32_t flags = 0, HostType host = HostType::Actor)
    {
        const auto name = Vm.GetNameTable().Find(machine);
        REQUIRE(name != 0);
        const auto entity = Vm.CreateEntity(host, name, flags, 0);
        REQUIRE(!entity.IsZero());
        return entity;
    }

    void Begin(std::uint32_t count)
    {
        const auto frame = Vm.BeginStep(LogicDt, ++Frame);
        if (frame.Status != StepStatus::Ok || frame.MessageCount != count)
        {
            std::fprintf(stderr, "Frame %u: status %d, message count %u (expected %u)\n",
                Frame, static_cast<int>(frame.Status), frame.MessageCount, count);
            std::fputs(Vfs.Log.c_str(), stderr);
            REQUIRE(false);
        }
    }

    void Step(std::uint32_t count = 0)
    {
        Begin(count);
        Vm.EndStep();
        REQUIRE(Vm.GetState() == RuntimeState::Running);
    }

    template<class Message>
    void Send(Handle target, const Message& message, ProducerKey producer = {})
    {
        REQUIRE(Vm.WriteInboundRaw(Message::MessageId, target, &message, Message::WireSize, producer) == BufferStatus::Ok);
    }

    void Signal(Handle target, std::string_view name, std::int32_t param = 0)
    {
        const auto id = Vm.GetNameTable().Find(name);
        REQUIRE(id != 0);
        Send(target, Core::Signal{id, param, {}});
    }

    ActionTicket Acquire(std::uint32_t index = 0)
    {
        ActionTicket result;
        REQUIRE(Vm.AcquireActionTicket(index, result) == lf::LF_TICKET_OK);
        return result;
    }

    void Complete(const ActionTicket& ticket, Result result = Result::Succeeded)
    {
        REQUIRE(Vm.SubmitActionDone(ticket, result) == BufferStatus::Ok);
    }

    Handle Rebind(Handle current, HostType host, Handoff policy, ActionTicket* ticket = nullptr)
    {
        Handle next;
        std::uint16_t epoch = 0;
        ActionTicket issuedTicket;
        bool issued = false;
        REQUIRE(Vm.Rebind(current, host, 0, policy, next, epoch, issuedTicket, issued));
        REQUIRE(next.GetEntityId() == current.GetEntityId() && next.GetHostType() == host);
        REQUIRE(issued == (ticket != nullptr));
        if (ticket)
        {
            REQUIRE(issuedTicket.Handle == next && issuedTicket.StartEpoch == epoch);
            *ticket = issuedTicket;
        }
        return next;
    }
};

class FrameReader
{
public:
    explicit FrameReader(BufferSlice slice) : Bytes(slice) { REQUIRE(slice.Data && slice.Size >= sizeof(FrameHeader)); }

    MessageView Next()
    {
        REQUIRE(Cursor <= Bytes.Size && Bytes.Size - Cursor >= sizeof(MessageHeader));
        const auto header = ReadUnaligned<MessageHeader>(Bytes.Data + Cursor);
        Cursor += sizeof(MessageHeader);
        REQUIRE(Bytes.Size - Cursor >= header.PayloadSize);
        const MessageView message{header.MessageId, header.PayloadSize, header.GetTarget(), Bytes.Data + Cursor};
        Cursor += header.PayloadSize;
        return message;
    }

    void ExpectEnd() const { REQUIRE(Cursor == Bytes.Size); }

private:
    BufferSlice Bytes;
    std::size_t Cursor = sizeof(FrameHeader);
};

template<class Message>
Message Payload(MessageView view)
{
    REQUIRE(view.MessageId == Message::MessageId && view.PayloadSize == Message::WireSize);
    return ReadUnaligned<Message>(view.Payload);
}

inline void ExpectInbound(World& world, std::initializer_list<std::uint16_t> ids)
{
    const auto input = RuntimeTestAccess::Inbound(world.Vm);
    FrameReader reader(input);
    REQUIRE(ReadUnaligned<FrameHeader>(input.Data).MessageCount == ids.size());
    for (const auto id : ids)
        REQUIRE(reader.Next().MessageId == id);
    reader.ExpectEnd();
}

void MessageMapDefinition();
void MessageMapReference();
void MessageMapReload();
void MessageMapInvalidSchema();
void BufferMappedRoundtrip10K();
void BufferMappedTransform10K();
void MessageMapDifferentLayouts();
void MessageMapSingleRow();
void MessageMapMixedDispatch();
void MessageMapPartialFailure();
void MessageMapPolicy();
void MessageMapIsolation();
void GCAdaptiveLowPressure();
void GCAdaptiveSustainedAllocation();
void GCAdaptiveBurstRecovery();
void GCAdaptiveMemoryLimit();
void GCAdaptiveMultiRuntime();
void GCAdaptiveLifecycle();
void GCFixedDeterministicCompatibility();
void GCLargeLiveHeap();
void GCLargeTableTraversal();
void GCCoroutineStackPressure();
void GCAtomicPressure();
void GCSweepPressure();
void GCBurstLifecycle();
void GCAssistTransfer();
void GCMultiRuntimeIsolation();
void FrameworkDriverCompatibility();
void BufferBatchView10K();
void BufferBatchForward10K();
void MixedBatchDispatch();
void BatchLifetime();
void BatchOverflow();
void BatchFixedLayouts();
void FullCoreSchema();
void CrossLangBinaryFixture();
void ExtendedTypesAndStrictReject();
void CancellationAndHandoff();
void RuntimeIsolation();
void RuntimePolicies();
void QueueCapacities();
void CAbiCallbackGuards();
void CompletionAuthorityMatrix();
void ConfigValidationAndPresets();
void CAbiSmoke();
void OomProtectedBoundary();
void SchemaHashPolicies();
void HotReloadAtomicTransaction();
void DebuggerPausedThreadStack();
void HandleGenerationAndPayload();
void SyncFailureReceiptInDispatch();
}

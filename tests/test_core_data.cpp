// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/buffer.hpp"
#include "luauflow/generated/Core.buffer.gen.hpp"
#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"
#include "luauflow/name_table.hpp"
#include "luauflow/presentation.hpp"

#if !defined(LUAUFLOW_SHARED)
#include "lua.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <thread>

namespace
{
using namespace lf;
namespace Core = gen::Core;
namespace Realtime = gen::CoreRealtime;
using enum BufferStatus;
using Policy = Core::MigrationHandoffPolicy;

#define REQUIRE(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); std::abort(); \
} } while (false)

constexpr std::uint64_t RuntimeId = 17;
static_assert(Fixed{Fixed::MinRaw}.IsInValidRange() && Fixed{Fixed::MaxRaw}.IsInValidRange());
static_assert(!Fixed{Fixed::MinRaw - 1}.IsInValidRange() && !Fixed{Fixed::MaxRaw + 1}.IsInValidRange());

template<class T>
BufferSlice Bytes(const T& value)
{
    return {reinterpret_cast<const std::uint8_t*>(&value), sizeof(T)};
}

template<class T>
T Load(const std::uint8_t* bytes)
{
    return ReadUnaligned<T>(bytes);
}

void RegisterCore(SchemaRegistry& registry, bool deterministic = false)
{
    Core::RegisterSchema(registry);
    REQUIRE(registry.Finalize(deterministic) == SchemaStatus::Ok);
}

void TestNamesAndPresentation()
{
    NameTable names;
    REQUIRE(names.Intern("") == 0);
    const auto attack = names.Intern("Attack");
    const auto hitReact = names.Intern("HitReact");
    REQUIRE(attack == 1 && hitReact == 2 && names.Intern("Attack") == attack);
    auto candidate = names.CreateCandidate();
    auto stale = names.CreateCandidate();
    const auto utf8 = candidate.Intern("\xE6\x94\xBB\xE5\x87\xBB");
    REQUIRE(utf8 == 3 && names.GetName(utf8).empty());
    REQUIRE(!candidate.CommitCandidate(std::move(stale)));
    REQUIRE(names.CommitCandidate(std::move(candidate)));
    REQUIRE(!names.CommitCandidate(std::move(stale)));
    REQUIRE(names.GetName(utf8) == "\xE6\x94\xBB\xE5\x87\xBB");
    REQUIRE(names.GetName(attack) == "Attack" && names.Find("HitReact") == hitReact);
    names.Freeze();
    REQUIRE(names.Intern("Missing") == 0 && names.Intern("Attack") == attack);
    auto frozen = names.CreateCandidate();
    REQUIRE(frozen.Intern("Missing") == 0 && frozen.IsFrozen());

    ActionCatalog catalog;
    REQUIRE(catalog.Register({hitReact, 2, 350}, names.GetName(hitReact)));
    REQUIRE(catalog.Register({attack, 1, 600}, names.GetName(attack)));
    REQUIRE(!catalog.Register({utf8, 1, 1}, names.GetName(utf8)));
    REQUIRE(!catalog.Register({utf8, 3, 1}, "Attack"));
    catalog.Freeze();
    REQUIRE(catalog.IsFrozen() && !catalog.Register({utf8, 3, 1}, names.GetName(utf8)));
    REQUIRE(catalog.FindByNameId(attack)->DurationMs == 600 && catalog.FindByNameId(0) == nullptr);
    REQUIRE(catalog.ComputeHash() == 0x7B6BC32079D18C4Bull);
    REQUIRE(SyncedState{} == SyncedState{});
}

void TestSchema()
{
    SchemaRegistry core;
    RegisterCore(core, true);
    REQUIRE(core.GetModuleCount() == 1 && core.GetModule(0).Hash == Core::SchemaHash);
    REQUIRE(core.GetCombinedHash() == Fnv1a64("Core=A0F1EF27AA1F6C7F\n"));
    REQUIRE(core.FindMessageMeta(Core::CancelAction::MessageId)->HasAsyncToken == false);
    REQUIRE(core.FindMessageMeta(gen::CoreRealtime::MoveTo::MessageId) == nullptr);
    REQUIRE(core.GetModule(1).Name.empty());

    SchemaRegistry full;
    gen::CoreRealtime::RegisterSchema(full);
    gen::CorePresentation::RegisterSchema(full);
    gen::CoreDeterminism::RegisterSchema(full);
    Core::RegisterSchema(full);
    REQUIRE(full.Finalize(true) == SchemaStatus::NonDeterministicModule);
    REQUIRE(full.Finalize(false) == SchemaStatus::Ok);
    REQUIRE(full.GetCombinedHash() == 0x94D51253A553B371ull);
    REQUIRE(full.GetModuleCount() == 4);
    REQUIRE(full.GetModule(0).Name == "Core" && full.GetModule(1).Name == "CoreDeterminism");
    REQUIRE(full.GetModule(2).Name == "CorePresentation" && full.GetModule(3).Name == "CoreRealtime");
    const auto* move = full.FindMessageMeta(gen::CoreRealtime::MoveTo::MessageId);
    REQUIRE(move && move->HasAsyncToken && move->TokenOffset == offsetof(gen::CoreRealtime::MoveTo, Token));
    REQUIRE(full.Register("Late", 1, {}, true, {}, {}) == SchemaStatus::Frozen);

    SchemaRegistry missing;
    REQUIRE(missing.Finalize(false) == SchemaStatus::MissingCore);
    Core::RegisterSchema(missing);
    constexpr std::array dependency{std::string_view{"Middle"}};
    constexpr std::array transitive{std::string_view{"Leaf"}};
    REQUIRE(missing.Register("Top", 0, dependency, true, {}, {}) == SchemaStatus::Ok);
    REQUIRE(missing.Register("Middle", 0, transitive, true, {}, {}) == SchemaStatus::Ok);
    REQUIRE(missing.Finalize(false) == SchemaStatus::MissingImport);
    REQUIRE(missing.Register("Leaf", 0, {}, true, {}, {}) == SchemaStatus::Ok);
    REQUIRE(missing.Finalize(true) == SchemaStatus::Ok);

    SchemaRegistry flags;
    Core::RegisterSchema(flags);
    constexpr std::array coreImport{std::string_view{"Core"}};
    constexpr std::array flagA{FlagExtension{"Core", "StateFlags", 0x0Cu}};
    constexpr std::array flagB{FlagExtension{"Core", "StateFlags", 0x04u}};
    constexpr std::array other{FlagExtension{"Core", "OtherFlags", 0x04u}};
    REQUIRE(flags.Register("A", 0, coreImport, true, {}, flagA) == SchemaStatus::Ok);
    REQUIRE(flags.Register("B", 0, coreImport, true, {}, other) == SchemaStatus::Ok);
    REQUIRE(flags.Register("C", 0, coreImport, true, {}, flagB) == SchemaStatus::FlagConflict);
    REQUIRE(flags.GetModuleCount() == 3 && flags.Finalize(false) == SchemaStatus::FlagConflict);

    SchemaRegistry duplicate;
    Core::RegisterSchema(duplicate);
    constexpr std::array colliding{Core::Messages.front()};
    REQUIRE(duplicate.Register("Duplicate", 0, {}, true, colliding, {}) == SchemaStatus::DuplicateMessageId);
    REQUIRE(duplicate.Finalize(false) == SchemaStatus::DuplicateMessageId);
}

void TestHandles()
{
    HandleRegistry handles;
    REQUIRE(handles.Allocate(HostType::Invalid).IsZero());
    Handle a = handles.Allocate(HostType::Actor, 70, 3);
    const auto original = a;
    const auto entityId = a.GetEntityId();
    REQUIRE(a.IsValid() && a.GetGeneration() == 1);
    REQUIRE(!handles.IsValidExact({entityId}));
    const auto resolved = handles.ResolveById(a.WithHostType(HostType::Custom).Raw);
    REQUIRE(resolved.Handle == a && resolved.HostEpoch == 1 && resolved.HostUserData == 70 && resolved.ScriptName == 3);

    std::uint16_t epoch = 0;
    a = handles.Rebind(a, HostType::Mass, 99, epoch);
    REQUIRE(epoch == 2 && a.GetEntityId() == entityId && !handles.IsValidExact(original));
    REQUIRE(!handles.Destroy(original));
    for (std::uint32_t i = 3; i <= 65535; ++i)
    {
        a = handles.Rebind(a, HostType::Mass, 99, epoch);
        REQUIRE(epoch == i);
    }
    a = handles.Rebind(a, HostType::Virtual, 8, epoch);
    REQUIRE(epoch == 1 && handles.IsValidExact(a));

    handles.FindInFlight(a)->ActiveToken = 10;
    const HandleRegistry& borrowed = handles;
    REQUIRE(borrowed.FindInFlight(a)->ActiveToken == 10);
    REQUIRE(handles.Destroy(a));
    REQUIRE(handles.ResolveById(entityId).Handle.IsZero());
    const auto b = handles.Allocate(HostType::Actor);
    REQUIRE(b.GetSlot() == a.GetSlot() && b.GetGeneration() == a.GetGeneration() + 1);
    REQUIRE(!handles.IsValidExact(a) && handles.FindInFlight(b)->ActiveToken == 0);
}

ActionTicket StartAction(HandleRegistry& handles, Handle target, std::uint32_t token)
{
    const auto epoch = handles.ResolveById(target.GetEntityId()).HostEpoch;
    *handles.FindInFlight(target) = {token, target, epoch, epoch, false, false};
    return {RuntimeId, target, token, epoch, 0};
}

struct InboundReader
{
    BufferSlice Bytes;
    FrameHeader Header;
    std::size_t Offset = sizeof(FrameHeader);

    explicit InboundReader(BufferSlice bytes) : Bytes(bytes)
    {
        REQUIRE(Bytes.Size >= sizeof(FrameHeader));
        Header = Load<FrameHeader>(Bytes.Data);
        REQUIRE(Header.Magic == FrameHeader::ExpectedMagic);
        REQUIRE(Header.PayloadBytes == Bytes.Size - sizeof(FrameHeader));
        REQUIRE((Header.Flags & FrameHeader::DirectionFlag) == 0);
    }

    MessageView Next()
    {
        REQUIRE(Bytes.Size - Offset >= sizeof(MessageHeader));
        const auto header = Load<MessageHeader>(Bytes.Data + Offset);
        Offset += sizeof(header);
        REQUIRE(Bytes.Size - Offset >= header.PayloadSize);
        const MessageView result{header.MessageId, header.PayloadSize, header.GetTarget(), Bytes.Data + Offset};
        Offset += header.PayloadSize;
        return result;
    }

    template<class T>
    T Read()
    {
        const auto parsed = Next().ReadAs<T>();
        REQUIRE(parsed);
        return *parsed;
    }
};

void TestInboundFifo()
{
    SchemaRegistry schema;
    RegisterCore(schema);
    HandleRegistry handles;
    const auto a = handles.Allocate(HostType::Actor);
    const auto b = handles.Allocate(HostType::Actor);
    const auto c = handles.Allocate(HostType::Actor);
    InboundBuffer buffer(schema, handles, RuntimeId, 70, 3);
    const Core::ActionDone raw{2, 1, Core::ActionResult::Succeeded};
    REQUIRE(buffer.WriteRaw(0x0010, b, Bytes(raw)) == ForbiddenMessage);
    REQUIRE(buffer.Write(b, raw) == ForbiddenMessage);
    const auto earlier = StartAction(handles, c, 1);
    REQUIRE(buffer.SubmitActionDone(earlier, Core::ActionResult::Succeeded) == Ok);
    MigrationResult migration;
    REQUIRE(buffer.Rebind(a, HostType::Mass, 0, Policy::ContinueExisting, migration) == Ok);
    const auto ticket = StartAction(handles, b, 2);
    REQUIRE(buffer.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == Ok);
    REQUIRE(buffer.SubmitActionDone(ticket, Core::ActionResult::Succeeded) == InvalidTicket);
    REQUIRE(buffer.QueueSpawn(b, {1, 2, 3, 1}) == Overflow);
    const auto overflowTicket = StartAction(handles, migration.NewHandle, 9);
    REQUIRE(buffer.SubmitActionDone(overflowTicket, Core::ActionResult::Failed) == Overflow);
    REQUIRE(!handles.FindInFlight(migration.NewHandle)->bCompleted);
    REQUIRE(buffer.Rebind(b, HostType::Virtual, 0, Policy::Cancel, migration) == Overflow);
    REQUIRE(handles.IsValidExact(b) && handles.ResolveById(b.GetEntityId()).HostEpoch == 1);

    // After the first 19B receipt, 19B remain. The 23B migration still owns the head.
    REQUIRE(buffer.FlushToFront(10) == Ok);
    InboundReader first(buffer.Front());
    REQUIRE(first.Header.MessageCount == 1 && first.Header.FrameIndex == 10);
    REQUIRE(first.Read<Core::ActionDone>().Token == 1);
    REQUIRE(!handles.FindInFlight(b)->bTerminalDeliveredToLuau);
    REQUIRE(buffer.Write(b, Core::Signal{7, 8, a}) == Ok);
    REQUIRE(buffer.FlushToFront(11) == Busy);
    REQUIRE(first.Offset == first.Bytes.Size);
    buffer.EndFrame();

    REQUIRE(buffer.FlushToFront(11) == Ok);
    InboundReader second(buffer.Front());
    REQUIRE(second.Header.MessageCount == 1 && second.Read<Core::HostMigrated>().NewEpoch == 2);
    buffer.EndFrame();
    REQUIRE(buffer.FlushToFront(12) == Ok);
    InboundReader third(buffer.Front());
    REQUIRE(third.Header.MessageCount == 1 && third.Read<Core::ActionDone>().Token == 2);
    REQUIRE(handles.FindInFlight(b)->bTerminalDeliveredToLuau);
    buffer.EndFrame();
    REQUIRE(buffer.FlushToFront(13) == Ok);
    InboundReader fourth(buffer.Front());
    REQUIRE(fourth.Header.MessageCount == 1 && fourth.Read<Core::Signal>().Param == 8);
    REQUIRE(fourth.Header.SchemaHashLo == static_cast<std::uint32_t>(schema.GetCombinedHash()));
}

void TestInboundFifoBacklog()
{
    SchemaRegistry schema;
    RegisterCore(schema);
    HandleRegistry handles;
    // Two controls leave room for exactly one event. The next frame fits all
    // three live events while the arena still contains the consumed prefix.
    constexpr auto capacity = sizeof(FrameHeader) + 3 * (sizeof(MessageHeader) + Core::Signal::WireSize);
    InboundBuffer exact(schema, handles, RuntimeId, capacity, 2);
    const auto a = handles.Allocate(HostType::Virtual);
    const auto b = handles.Allocate(HostType::Virtual);
    REQUIRE(exact.QueueSpawn(a, {1, 0, 0, 1}) == Ok);
    REQUIRE(exact.QueueSpawn(b, {2, 0, 0, 1}) == Ok);
    for (int i = 0; i < 4; ++i)
        REQUIRE(exact.Write(a, Core::Signal{7, i, b}) == Ok);
    REQUIRE(exact.FlushToFront(1) == Ok);
    InboundReader first(exact.Front());
    REQUIRE(first.Header.MessageCount == 3);
    REQUIRE(first.Read<Core::EntitySpawned>().Script == 1);
    REQUIRE(first.Read<Core::EntitySpawned>().Script == 2);
    REQUIRE(first.Read<Core::Signal>().Param == 0 && first.Offset == first.Bytes.Size);
    exact.EndFrame();
    REQUIRE(exact.FlushToFront(2) == Ok);
    InboundReader rest(exact.Front());
    REQUIRE(rest.Header.MessageCount == 3 && rest.Bytes.Size == capacity);
    for (int i = 1; i < 4; ++i)
        REQUIRE(rest.Read<Core::Signal>().Param == i);
    REQUIRE(rest.Offset == rest.Bytes.Size);
    exact.EndFrame();

    InboundBuffer buffer(schema, handles, RuntimeId, 70, 0);
    constexpr std::int32_t initialCount = 17;
    constexpr std::int32_t appendedCount = 20;
    for (std::int32_t i = 0; i < initialCount; ++i)
        REQUIRE(buffer.Write({}, Core::Signal{7, i, {}}) == Ok);

    for (std::int32_t i = 0; i < initialCount + appendedCount; ++i)
    {
        REQUIRE(buffer.FlushToFront(static_cast<std::uint32_t>(i)) == Ok);
        InboundReader frame(buffer.Front());
        REQUIRE(frame.Header.MessageCount == 1);
        if (i < appendedCount / 2)
            REQUIRE(buffer.Write({}, Core::Signal{7, initialCount + i, {}}) == Ok);
        if (i == initialCount - 1)
        {
            for (std::int32_t j = appendedCount / 2; j < appendedCount; ++j)
                REQUIRE(buffer.Write({}, Core::Signal{7, initialCount + j, {}}) == Ok);
        }
        REQUIRE(frame.Read<Core::Signal>().Param == i && frame.Offset == frame.Bytes.Size);
        buffer.EndFrame();
    }
    REQUIRE(buffer.FlushToFront(100) == Ok);
    REQUIRE(InboundReader(buffer.Front()).Header.MessageCount == 0);
}

struct AllocationBudget
{
    static constexpr auto Unlimited = (std::numeric_limits<std::size_t>::max)();
    std::size_t Remaining = Unlimited;

    BufferAllocationPolicy Policy()
    {
        return {[](void* context, std::size_t) noexcept {
            auto& budget = *static_cast<AllocationBudget*>(context);
            if (budget.Remaining == Unlimited)
                return true;
            if (budget.Remaining == 0)
                return false;
            --budget.Remaining;
            return true;
        }, this};
    }
};

void TestNativeInboundAllocation()
{
    SchemaRegistry schema;
    RegisterCore(schema, true);
    HandleRegistry handles;
    const auto target = handles.Allocate(HostType::Actor);
    AllocationBudget budget;
    InboundBuffer fifo(schema, handles, RuntimeId, 128, 1, false, sizeof(FrameHeader), budget.Policy());
    REQUIRE(fifo.Write(target, Core::Signal{7, 1, {}}) == Ok);
    budget.Remaining = 0;
    REQUIRE(fifo.Write(target, Core::Signal{7, 2, {}}) == OutOfMemory); // Event storage.
    budget.Remaining = 1;
    REQUIRE(fifo.Write(target, Core::Signal{7, 3, {}}) == OutOfMemory); // Payload storage after event reserve.
    budget.Remaining = AllocationBudget::Unlimited;
    REQUIRE(fifo.Write(target, Core::Signal{7, 4, {}}) == Ok);
    REQUIRE(fifo.FlushToFront(1) == Ok);
    InboundReader frame(fifo.Front());
    REQUIRE(frame.Header.MessageCount == 2);
    REQUIRE(frame.Read<Core::Signal>().Param == 1);
    REQUIRE(frame.Read<Core::Signal>().Param == 4 && frame.Offset == frame.Bytes.Size);

    InboundBuffer sorted(schema, handles, RuntimeId, 128, 2, true, sizeof(FrameHeader), budget.Policy());
    const auto ticket = StartAction(handles, target, 9);
    REQUIRE(sorted.Write(target, Core::Signal{7, 5, {}}, {0, 2}) == Ok);
    REQUIRE(sorted.SubmitActionDone(ticket, Core::ActionResult::Succeeded, {0, 1}) == Ok);
    budget.Remaining = 0;
    REQUIRE(sorted.FlushToFront(1) == OutOfMemory && sorted.Front().Size == 0);
    REQUIRE(!handles.FindInFlight(target)->bTerminalDeliveredToLuau);
    budget.Remaining = AllocationBudget::Unlimited;
    REQUIRE(sorted.FlushToFront(1) == Ok);
    InboundReader retried(sorted.Front());
    REQUIRE(retried.Header.MessageCount == 2);
    REQUIRE(retried.Read<Core::ActionDone>().Token == 9);
    REQUIRE(retried.Read<Core::Signal>().Param == 5 && retried.Offset == retried.Bytes.Size);
    REQUIRE(handles.FindInFlight(target)->bTerminalDeliveredToLuau);

    budget.Remaining = 0;
    MigrationResult migration;
    REQUIRE(fifo.Rebind(target, HostType::Mass, 0, Policy::Cancel, migration) == OutOfMemory);
    REQUIRE(handles.IsValidExact(target) && handles.ResolveById(target.GetEntityId()).HostEpoch == 1);
    InboundBuffer noControls(schema, handles, RuntimeId, 128, 1, false, sizeof(FrameHeader), budget.Policy());
    REQUIRE(noControls.QueueSpawn(target, {1, 0, 0, 1}) == OutOfMemory);
}

void TestMigration()
{
    SchemaRegistry schema;
    RegisterCore(schema);
    // Exercise the credential check independently of normal migration retirement.
    for (const bool missingHandle : {false, true})
    {
        HandleRegistry handles;
        const auto target = handles.Allocate(HostType::Actor);
        InboundBuffer buffer(schema, handles, RuntimeId, 128, 1);
        StartAction(handles, target, 18);
        auto* slot = handles.FindInFlight(target);
        if (missingHandle)
            slot->ActiveHandle = {};
        else
            ++slot->ActiveEpoch;
        MigrationResult moved;
        REQUIRE(buffer.Rebind(target, HostType::Mass, 0, Policy::ContinueExisting, moved) == Ok);
        REQUIRE(moved.ReplacementTicket.Token == 0 && handles.FindInFlight(moved.NewHandle)->ActiveToken == 0);
        REQUIRE(buffer.FlushToFront(1) == Ok);
        REQUIRE(InboundReader(buffer.Front()).Read<Core::HostMigrated>().ActiveToken == 0);
    }

    constexpr std::array policies{Policy::ContinueExisting, Policy::Reemit, Policy::Cancel};
    for (std::size_t i = 0; i < policies.size(); ++i)
    {
        for (std::size_t j = 0; j < policies.size(); ++j)
        {
            HandleRegistry handles;
            const auto target = handles.Allocate(HostType::Actor);
            InboundBuffer buffer(schema, handles, RuntimeId, 128, 2);
            const auto ticket = StartAction(handles, target, 19);
            MigrationResult first, second;
            REQUIRE(buffer.QueueSpawn(target, {1, 2, 3, 1}) == Ok);
            REQUIRE(buffer.Rebind(target, HostType::Mass, 1, policies[i], first) == Ok);
            REQUIRE(buffer.Rebind(first.NewHandle, HostType::Virtual, 2, policies[j], second) == Ok);
            const auto expected = policies[(std::max)(i, j)];
            REQUIRE(first.NewEpoch == 2 && second.NewEpoch == 3 && second.Policy == expected);
            REQUIRE(buffer.SubmitActionDone(ticket, Core::ActionResult::Failed) == InvalidTicket);
            REQUIRE(second.ReplacementTicket.Token == (expected == Policy::ContinueExisting ? 19u : 0u));
            REQUIRE(buffer.FlushToFront(1) == Ok);
            InboundReader reader(buffer.Front());
            REQUIRE(reader.Header.MessageCount == 2);
            REQUIRE(reader.Read<Core::EntitySpawned>().HostEpoch == 1);
            const auto migrated = reader.Next();
            const auto payload = migrated.ReadAs<Core::HostMigrated>();
            REQUIRE(payload && migrated.Target == second.NewHandle && payload->ActiveToken == 19);
            REQUIRE(payload->PrevEpoch == 1 && payload->NewEpoch == 3 && payload->HandoffPolicy == expected);
            REQUIRE(payload->PrevHost == static_cast<std::uint8_t>(HostType::Actor));
            REQUIRE(payload->NewHost == static_cast<std::uint8_t>(HostType::Virtual));
        }
    }

    for (const bool deterministic : {false, true})
    {
        HandleRegistry handles;
        const auto target = handles.Allocate(HostType::Actor);
        InboundBuffer buffer(schema, handles, RuntimeId, 128, 2, deterministic);
        const auto oldTicket = StartAction(handles, target, 20);
        MigrationResult first, second;
        REQUIRE(buffer.Rebind(target, HostType::Mass, 0, Policy::ContinueExisting, first, {0, 1}) == Ok);
        REQUIRE(buffer.SubmitActionDone(oldTicket, Core::ActionResult::Succeeded, {0, 2}) == InvalidTicket);
        REQUIRE(buffer.SubmitActionDone(first.ReplacementTicket, Core::ActionResult::Succeeded, {0, 2}) == Ok);
        REQUIRE(buffer.Rebind(first.NewHandle, HostType::Virtual, 0, Policy::Cancel, second, {0, 3}) == Ok);
        REQUIRE(second.Policy == Policy::ContinueExisting && second.ReplacementTicket.Token == 0);
        REQUIRE(buffer.FlushToFront(1) == Ok);
        InboundReader reader(buffer.Front());
        const auto migration = reader.Read<Core::HostMigrated>();
        REQUIRE(migration.ActiveToken == 20 && migration.PrevEpoch == 1 && migration.NewEpoch == 3);
        REQUIRE(migration.HandoffPolicy == Policy::ContinueExisting);
        REQUIRE(reader.Read<Core::ActionDone>().HostEpoch == 2);
        REQUIRE(handles.FindInFlight(second.NewHandle)->bTerminalDeliveredToLuau);
        buffer.EndFrame();

        MigrationResult afterDelivery;
        REQUIRE(buffer.Rebind(second.NewHandle, HostType::Mass, 0, Policy::Reemit, afterDelivery, {0, 1}) == Ok);
        const auto fresh = StartAction(handles, afterDelivery.NewHandle, 21);
        REQUIRE(buffer.AlignPendingMigration(fresh.Handle));
        REQUIRE(buffer.FlushToFront(2) == Ok);
        InboundReader next(buffer.Front());
        const auto aligned = next.Read<Core::HostMigrated>();
        REQUIRE(aligned.ActiveToken == 21 && aligned.HandoffPolicy == Policy::ContinueExisting);
    }
}

void TestDeterministicInbound()
{
    SchemaRegistry schema;
    RegisterCore(schema, true);
    HandleRegistry handles;
    const auto a = handles.Allocate(HostType::Mass);
    const auto b = handles.Allocate(HostType::Actor);
    InboundBuffer buffer(schema, handles, RuntimeId, 512, 6, true);
    InboundStaging staging(1, 2);
    const Core::Signal staged{1, 100, {}};
    REQUIRE(staging.PushEvent(0, Core::Id::Signal, a, Bytes(staged), {0, 1}) == Ok);
    REQUIRE(buffer.QueueDespawn(a, {1}, {1, 1}) == Ok);
    REQUIRE(buffer.Write(b, Core::Signal{1, 400, {}}, {0, 2}) == Ok);
    REQUIRE(buffer.Write(a, Core::Signal{1, 300, {}}, {1, 2}) == Ok);
    REQUIRE(buffer.Write(a.WithHostType(HostType::Custom), Core::Signal{1, 200, {}}, {0, 3}) == Ok);
    REQUIRE(buffer.Write(a, Core::Perceived{{}, 1, 1}, {0, 4}) == Ok);
    MigrationResult migrate;
    REQUIRE(buffer.Rebind(b, HostType::Virtual, 0, Policy::Cancel, migrate, {1, 3}) == Ok);
    REQUIRE(buffer.QueueSpawn(b, {1, 0, 0, 1}, {1, 4}) == Ok);
    REQUIRE(buffer.QueueSpawn(a, {2, 0, 0, 1}, {1, 5}) == Ok);
    const auto eventConsumer = [](void* context, MessageView view, ProducerKey key) {
        return static_cast<InboundBuffer*>(context)->WriteRaw(view.MessageId, view.Target,
            {view.Payload, view.PayloadSize}, key);
    };
    REQUIRE(staging.Drain(&buffer, eventConsumer, nullptr) == Ok);
    REQUIRE(buffer.FlushToFront(1) == Ok);
    InboundReader frame(buffer.Front());
    REQUIRE((frame.Header.Flags & FrameHeader::SortedFlag) != 0 && frame.Header.MessageCount == 9);
    REQUIRE(frame.Read<Core::EntitySpawned>().Script == 2 && frame.Read<Core::EntitySpawned>().Script == 1);
    REQUIRE(frame.Read<Core::HostMigrated>().NewEpoch == 2);
    REQUIRE(frame.Read<Core::Perceived>().Sense == 1);
    for (const int expected : {100, 200, 300, 400})
        REQUIRE(frame.Read<Core::Signal>().Param == expected);
    REQUIRE(frame.Read<Core::EntityDespawned>().Reason == 1 && frame.Offset == frame.Bytes.Size);

    InboundBuffer small(schema, handles, RuntimeId, 70, 2, true);
    REQUIRE(small.QueueSpawn(a, {1, 0, 0, 1}, {1, 1}) == Ok);
    const auto ticket = StartAction(handles, a, 80);
    REQUIRE(small.SubmitActionDone(ticket, Core::ActionResult::Succeeded, {1, 2}) == Ok);
    REQUIRE(small.Write(a, Core::Signal{1, 0, {}}, {0, 1}) == Ok);
    REQUIRE(small.FlushToFront(1) == Overflow && small.Front().Size == 0);
    REQUIRE(!handles.FindInFlight(a)->bTerminalDeliveredToLuau);
    REQUIRE(small.FlushToFront(2) == Overflow && small.Front().Size == 0);

    InboundBuffer duplicate(schema, handles, RuntimeId, 100, 2, true);
    REQUIRE(duplicate.Write(a, Core::Signal{}) == InvalidProducerKey);
    REQUIRE(duplicate.Write(a, Core::Signal{1, 1, {}}, {0, 1}) == Ok);
    REQUIRE(duplicate.Write(a, Core::Signal{1, 2, {}}, {0, 1}) == Ok);
    REQUIRE(duplicate.FlushToFront(1) == InvalidProducerKey && duplicate.Front().Size == 0);
}

struct OutboundFrame
{
    FrameHeader Header;
    std::array<std::uint8_t, 128> Bytes{};
    std::size_t Size = sizeof(FrameHeader);

    template<class T>
    void Append(std::uint16_t id, Handle target, const T& payload)
    {
        const MessageHeader header{id, static_cast<std::uint16_t>(sizeof(T)),
            static_cast<std::uint32_t>(target.Raw), static_cast<std::uint32_t>(target.Raw >> 32)};
        std::memcpy(Bytes.data() + Size, &header, sizeof(header));
        Size += sizeof(header);
        std::memcpy(Bytes.data() + Size, &payload, sizeof(payload));
        Size += sizeof(payload);
        ++Header.MessageCount;
    }

    void Store(OutboundBuffer& buffer)
    {
        Header.PayloadBytes = static_cast<std::uint32_t>(Size - sizeof(FrameHeader));
        std::memcpy(Bytes.data(), &Header, sizeof(Header));
        std::memcpy(buffer.Storage().Data(), Bytes.data(), Size);
    }
};

void TestOutbound()
{
    SchemaRegistry schema;
    Core::RegisterSchema(schema);
    Realtime::RegisterSchema(schema);
    REQUIRE(schema.Finalize(false) == SchemaStatus::Ok);
    OutboundBuffer outbound(128, 128);
    OutboundFrame fixture;
    fixture.Header.Flags = FrameHeader::DirectionFlag;
    const auto hash = schema.GetCombinedHash();
    fixture.Header.SchemaHashLo = static_cast<std::uint32_t>(hash);
    fixture.Header.SchemaHashHi = static_cast<std::uint32_t>(hash >> 32);
    fixture.Header.FrameIndex = 0x12345678u;
    fixture.Append(Core::Id::CancelAction, {0x01000001}, Core::CancelAction{0x0A1B2C3D});
    fixture.Store(outbound);
    REQUIRE(outbound.Storage().SetSize(fixture.Size) && outbound.View().Size == 0);
    REQUIRE(outbound.Validate(fixture.Size, 1, schema) == Ok);
    REQUIRE(outbound.ComputeHash() == 0xA5010EB945466907ull);
    std::size_t offset = sizeof(FrameHeader);
    MessageView view;
    REQUIRE(outbound.ReadNext(offset, view) && view.Target.Raw == 0x01000001);
    REQUIRE(view.ReadAs<Core::CancelAction>()->Token == 0x0A1B2C3D);
    REQUIRE(!view.ReadAs<Core::RequestDespawn>() && !outbound.ReadNext(offset, view));

    auto debug = fixture;
    debug.Header.Flags |= FrameHeader::DebugFlag;
    debug.Append(Core::Id::DebugLog, {}, Core::DebugLog{2, 1, {345}});
    debug.Store(outbound);
    REQUIRE(outbound.Validate(debug.Size, 2, schema) == Ok);
    REQUIRE(outbound.ComputeHash() == 0xA5010EB945466907ull);

    constexpr Handle goal{0x0200000012345678};
    auto fields = debug;
    fields.Append(Realtime::Id::MoveToEntity, {}, Realtime::MoveToEntity{7, goal, 1.0f, 2});
    fields.Store(outbound);
    REQUIRE(outbound.Validate(fields.Size, 3, schema) == Ok);
    offset = sizeof(FrameHeader);
    REQUIRE(outbound.ReadNext(offset, view));
    REQUIRE(outbound.ReadNext(offset, view) && view.MessageId == Core::Id::DebugLog);
    constexpr auto valueOffset = offsetof(Core::DebugLog, Value);
    static_assert(valueOffset == 5);
    Fixed value;
    REQUIRE(view.ReadField(valueOffset, value) && value.Raw == 345 && value.IsInValidRange());
    REQUIRE(ReadUnaligned<Fixed>(view.Payload + valueOffset).IsInValidRange());
    REQUIRE(!view.ReadField(valueOffset + 1, value) && value.Raw == 345);
    REQUIRE(!view.ReadField((std::numeric_limits<std::size_t>::max)(), value));
    REQUIRE(outbound.ReadNext(offset, view) && view.MessageId == Realtime::Id::MoveToEntity);
    constexpr auto goalOffset = offsetof(Realtime::MoveToEntity, GoalEntity);
    static_assert(goalOffset == 4);
    Handle entity;
    REQUIRE(view.ReadField(goalOffset, entity) && entity.GetEntityId() == goal.GetEntityId());
    REQUIRE(ReadUnaligned<Handle>(view.Payload + goalOffset).GetEntityId() == goal.GetEntityId());
    REQUIRE(!outbound.ReadNext(offset, view));
    view.Payload = nullptr;
    REQUIRE(!view.ReadField(goalOffset, entity));

    auto wrongHash = fixture;
    wrongHash.Header.SchemaHashLo ^= 1;
    wrongHash.Store(outbound);
    REQUIRE(outbound.Validate(wrongHash.Size, 1, schema) == SchemaHashMismatch);
    REQUIRE(outbound.View().Data == nullptr && !outbound.ComputeHash());
    offset = sizeof(FrameHeader);
    REQUIRE(!outbound.ReadNext(offset, view));
    fixture.Store(outbound);
    REQUIRE(outbound.Validate(fixture.Size, 1, schema) == Ok);
    wrongHash = fixture;
    wrongHash.Header.SchemaHashHi ^= 1;
    wrongHash.Store(outbound);
    REQUIRE(outbound.Validate(wrongHash.Size, 1, schema) == SchemaHashMismatch);
    REQUIRE(outbound.View().Data == nullptr && !outbound.ComputeHash());
    REQUIRE(!outbound.ReadNext(offset, view));

    const auto expectInvalid = [&](OutboundFrame malformed, std::uint32_t yielded = 1) {
        malformed.Store(outbound);
        REQUIRE(outbound.Validate(malformed.Size, yielded, schema) == InvalidFrame);
        REQUIRE(outbound.View().Data == nullptr && !outbound.ComputeHash());
    };
    const auto invalidMessage = [&](std::uint16_t id, std::uint16_t size) {
        auto malformed = fixture;
        const MessageHeader header{id, size, 0, 0};
        std::memcpy(malformed.Bytes.data() + sizeof(FrameHeader), &header, sizeof(header));
        return malformed;
    };
    REQUIRE(outbound.Validate(31, 1, schema) == InvalidFrame);
    REQUIRE(outbound.Validate(129, 1, schema) == InvalidFrame);
    auto malformed = fixture;
    malformed.Header.Magic = 0;
    expectInvalid(malformed);
    malformed = fixture;
    malformed.Header.WireVersion = 2;
    expectInvalid(malformed);
    malformed = fixture;
    malformed.Header.Flags = FrameHeader::SortedFlag;
    expectInvalid(malformed);
    fixture.Store(outbound);
    REQUIRE(outbound.Validate(fixture.Size - 1, 1, schema) == InvalidFrame);
    malformed = fixture;
    malformed.Size = sizeof(FrameHeader) + sizeof(MessageHeader) - 1;
    expectInvalid(malformed);
    malformed.Size = fixture.Size - 1;
    expectInvalid(malformed);
    expectInvalid(invalidMessage(0x9999, 4));
    malformed = {};
    malformed.Header = fixture.Header;
    malformed.Header.MessageCount = 0;
    malformed.Append(Core::Id::EntityDespawned, {}, Core::EntityDespawned{1});
    expectInvalid(malformed);
    malformed = invalidMessage(Core::Id::CancelAction, 3);
    --malformed.Size;
    expectInvalid(malformed);
    malformed = fixture;
    ++malformed.Size;
    expectInvalid(malformed);
    expectInvalid(fixture, 0);
    malformed = fixture;
    malformed.Header.MessageCount = 2;
    expectInvalid(malformed, 2);
    outbound.Reset();
    REQUIRE(outbound.View().Size == 0);
#ifndef NDEBUG
    const auto& raw = outbound.Storage();
    REQUIRE(std::all_of(raw.Data(), raw.Data() + raw.Capacity(), [](std::uint8_t byte) { return byte == 0xDD; }));
#endif
}

void TestRawStorage()
{
    RawBuffer buffer(64, 90);
    buffer.Data()[0] = 42;
    REQUIRE(buffer.SetSize(1));
    REQUIRE(buffer.Reserve(91) == Overflow);
    REQUIRE(buffer.Size() == 1 && buffer.Capacity() == 64);
    REQUIRE(buffer.Reserve(70) == Ok);
    REQUIRE(buffer.Size() == 1 && buffer.Capacity() == 90 && buffer.Data()[0] == 42);
    REQUIRE(CreateLuauProtectedTrampoline(nullptr) < 0);
    REQUIRE(buffer.BindLuauBuffer(nullptr, 1) == InvalidArgument);
    REQUIRE(!buffer.PushLuauBuffer(nullptr) && buffer.GrowWithLuau(nullptr, 1, 70) == InvalidArgument);
    buffer.ReleaseLuauBuffer();
}

#if !defined(LUAUFLOW_SHARED)
void* LuaAllocator(void* context, void* pointer, std::size_t, std::size_t size)
{
    if (size == 0)
    {
        std::free(pointer);
        return nullptr;
    }
    return *static_cast<const bool*>(context) ? nullptr : std::realloc(pointer, size);
}

void TestLuauBacking()
{
    bool failAllocations = false;
    auto* state = lua_newstate(LuaAllocator, &failAllocations);
    REQUIRE(state);
    lua_callbacks(state)->panic = [](lua_State*, int) { REQUIRE(false); };
    failAllocations = true;
    REQUIRE(CreateLuauProtectedTrampoline(state) <= 0 && lua_gettop(state) == 0);
    failAllocations = false;
    const auto trampoline = CreateLuauProtectedTrampoline(state);
    REQUIRE(trampoline > 0 && lua_gettop(state) == 0);
    RawBuffer buffer(64, 90);
    std::memset(buffer.Data(), 0, buffer.Capacity());
    buffer.Data()[0] = 42;
    REQUIRE(buffer.SetSize(1));
    REQUIRE(buffer.BindLuauBuffer(state, trampoline) == Ok && lua_gettop(state) == 0);
    REQUIRE(buffer.PushLuauBuffer(state));
    std::size_t luaCapacity = 0;
    const auto* originalBuffer = lua_tobuffer(state, -1, &luaCapacity);
    REQUIRE(originalBuffer == buffer.Data() && luaCapacity == 64 && buffer.Data()[0] == 42);
    buffer.Data()[6] = 99;
    REQUIRE(buffer.GrowWithLuau(state, 65, 70) == InvalidArgument);
    REQUIRE(buffer.GrowWithLuau(state, 7, 91) == Overflow);
    REQUIRE(buffer.Size() == 1 && buffer.Capacity() == 64 && buffer.Data() == originalBuffer);
    REQUIRE(lua_gettop(state) == 1 && lua_tobuffer(state, -1, &luaCapacity) == originalBuffer);
    REQUIRE(buffer.GrowWithLuau(state, 7, 70, true) == Ok);
    REQUIRE(buffer.Size() == 7 && buffer.Capacity() == 90);
    REQUIRE(lua_gettop(state) == 2 && lua_tobuffer(state, -1, &luaCapacity) == buffer.Data());
    REQUIRE(luaCapacity == 90 && buffer.Data()[0] == 42 && buffer.Data()[6] == 99);
    REQUIRE(lua_tobuffer(state, -2, &luaCapacity) == originalBuffer);
    lua_pop(state, 2);
    buffer.ReleaseLuauBuffer();

    SchemaRegistry schema;
    RegisterCore(schema);
    HandleRegistry handles;
    InboundBuffer inbound(schema, handles, RuntimeId, 8192, 1);
    REQUIRE(inbound.FrontStorage().BindLuauBuffer(state, trampoline) == Ok);
    // Make the growth larger than Luau's small-object allocation pool.
    constexpr std::int32_t events = 256;
    for (std::int32_t i = 0; i < events; ++i)
        REQUIRE(inbound.Write({}, Core::Signal{1, i, {}}) == Ok);
    const auto* oldFront = inbound.FrontStorage().Data();
    failAllocations = true;
    REQUIRE(inbound.FlushToFront(1) == OutOfMemory && inbound.Front().Size == 0);
    REQUIRE(inbound.FrontStorage().Data() == oldFront && inbound.FrontStorage().Capacity() == sizeof(FrameHeader));
    failAllocations = false;
    REQUIRE(inbound.FlushToFront(1) == Ok);
    REQUIRE(inbound.FrontStorage().PushLuauBuffer(state));
    REQUIRE(lua_tobuffer(state, -1, &luaCapacity) == inbound.Front().Data);
    InboundReader reader(inbound.Front());
    REQUIRE(reader.Header.MessageCount == static_cast<std::uint32_t>(events));
    for (std::int32_t i = 0; i < events; ++i)
        REQUIRE(reader.Read<Core::Signal>().Param == i);
    lua_pop(state, 1);
    inbound.EndFrame();
    inbound.FrontStorage().ReleaseLuauBuffer();

    lua_unref(state, trampoline);
    lua_close(state);
}
#endif

void TestStagingAllocation()
{
    AllocationBudget budget;
    InboundStaging staging(1, 3, budget.Policy());
    const Core::Signal first{1, 0, {}};
    const Core::Signal second{2, 0, {}};
    const ProducerKey firstKey{0, 1};
    const ProducerKey secondKey{0, 2};
    REQUIRE(staging.PushEvent(0, Core::Id::Signal, {}, Bytes(first), firstKey) == Ok);
    budget.Remaining = 0;
    REQUIRE(staging.PushEvent(0, Core::Id::Signal, {}, Bytes(second), secondKey) == OutOfMemory);

    std::uint32_t consumed = 0;
    const auto consume = [](void* context, MessageView view, ProducerKey key) {
        auto& count = *static_cast<std::uint32_t*>(context);
        const auto signal = view.ReadAs<Core::Signal>();
        REQUIRE(signal && signal->Name == key.LocalSeq && key.LocalSeq == ++count);
        return Ok;
    };
    REQUIRE(staging.Drain(&consumed, consume, nullptr) == Ok && consumed == 1);
    budget.Remaining = 1;
    REQUIRE(staging.PushEvent(0, Core::Id::Signal, {}, Bytes(second), secondKey) == Ok);
    REQUIRE(staging.Drain(&consumed, consume, nullptr) == Ok && consumed == 2);

    budget.Remaining = 2; // Shard array and first shard succeed, then the second shard fails.
    InboundStaging noStorage(2, 1, budget.Policy());
    REQUIRE(noStorage.PushEvent(0, Core::Id::Signal, {}, Bytes(first), firstKey) == OutOfMemory);
    REQUIRE(noStorage.PushReceiptCandidate(1, {}, Core::ActionResult::Failed) == OutOfMemory);
    REQUIRE(noStorage.Drain(nullptr, nullptr, nullptr) == OutOfMemory);
}

void TestStaging()
{
    constexpr std::size_t workers = 4;
    constexpr std::uint32_t eventsPerWorker = 400;
    InboundStaging staging(workers, 8);
    std::atomic<std::size_t> finished{0};
    std::array<std::thread, workers> threads;
    for (std::size_t i = 0; i < workers; ++i)
    {
        threads[i] = std::thread([&, i] {
            for (std::uint32_t n = 1; n <= eventsPerWorker; ++n)
            {
                const ProducerKey key = ProducerKey::Make(ProducerDomain::DeterministicSimEntity, i, n);
                const Core::Signal signal{n, 0, {}};
                BufferStatus status;
                do
                {
                    status = staging.PushEvent(i, Core::Id::Signal, {}, Bytes(signal), key);
                    if (status == Overflow)
                        std::this_thread::yield();
                } while (status == Overflow);
                REQUIRE(status == Ok);
            }
            const auto key = ProducerKey::Make(ProducerDomain::DeterministicSimEntity, i, eventsPerWorker + 1);
            while (staging.PushReceiptCandidate(i, {RuntimeId, {}, 9, 1, 0}, Core::ActionResult::Failed, key)
                == Overflow)
                std::this_thread::yield();
            finished.fetch_add(1, std::memory_order_release);
        });
    }
    struct Consumed
    {
        std::array<std::uint32_t, workers> Sequence{};
        std::array<bool, workers> Receipt{};
    } consumed;
    const auto eventConsumer = [](void* context, MessageView view, ProducerKey key) {
        auto& counters = *static_cast<Consumed*>(context);
        const auto slot = key.ProducerId & 0x00FFFFFFFFFFFFFFull;
        REQUIRE(slot < workers);
        const auto signal = view.ReadAs<Core::Signal>();
        REQUIRE(signal && signal->Name == key.LocalSeq && ++counters.Sequence[slot] == key.LocalSeq);
        return Ok;
    };
    const auto receiptConsumer = [](void* context, ReceiptCandidate receipt) {
        auto& counters = *static_cast<Consumed*>(context);
        const auto slot = receipt.Producer.ProducerId & 0x00FFFFFFFFFFFFFFull;
        REQUIRE(slot < workers && receipt.Producer.LocalSeq == eventsPerWorker + 1);
        REQUIRE(counters.Sequence[slot] == eventsPerWorker && !counters.Receipt[slot]);
        REQUIRE(receipt.Ticket.RuntimeId == RuntimeId && receipt.Ticket.Token == 9);
        REQUIRE(receipt.Result == Core::ActionResult::Failed);
        counters.Receipt[slot] = true;
        return Ok;
    };
    while (finished.load(std::memory_order_acquire) < workers)
    {
        REQUIRE(staging.Drain(&consumed, eventConsumer, receiptConsumer) == Ok);
        std::this_thread::yield();
    }
    for (auto& thread : threads)
        thread.join();
    REQUIRE(staging.Drain(&consumed, eventConsumer, receiptConsumer) == Ok);
    REQUIRE(std::all_of(consumed.Receipt.begin(), consumed.Receipt.end(), [](bool received) { return received; }));

    const Core::Signal signal{1, 0, {}};
    REQUIRE(staging.PushEvent(0, Core::Id::Signal, {}, Bytes(signal), {0, 1}) == Ok);
    REQUIRE(staging.Drain(nullptr, [](void*, MessageView, ProducerKey) { return Busy; }, nullptr) == Busy);
    REQUIRE(staging.PushReceiptCandidate(0, {RuntimeId, {}, 9, 1, 0}, Core::ActionResult::Failed,
        {0, eventsPerWorker + 1}) == Ok);
    Consumed retried;
    REQUIRE(staging.Drain(&retried, nullptr, receiptConsumer) == InvalidArgument && retried.Sequence[0] == 0);
    REQUIRE(staging.Drain(&retried, eventConsumer, nullptr) == InvalidArgument && retried.Sequence[0] == 1);
    retried.Sequence[0] = eventsPerWorker;
    REQUIRE(staging.Drain(&retried, nullptr, receiptConsumer) == Ok && retried.Receipt[0]);
    REQUIRE(staging.Drain(nullptr, nullptr, nullptr) == Ok);
}
}

int main()
{
    TestNamesAndPresentation();
    TestSchema();
    TestHandles();
    TestInboundFifo();
    TestInboundFifoBacklog();
    TestNativeInboundAllocation();
    TestMigration();
    TestDeterministicInbound();
    TestOutbound();
    TestRawStorage();
#if !defined(LUAUFLOW_SHARED)
    TestLuauBacking();
#endif
    TestStagingAllocation();
    TestStaging();
}

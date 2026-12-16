// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "core_acceptance.hpp"
#include "fixtures/generated/ExtendedTypes.buffer.gen.hpp"
#include "luauflow/replay.hpp"

#include <algorithm>

namespace acceptance
{
namespace
{
namespace Ext = gen::ExtendedTypes;
using Event = Ext::ExtendedEventView;
using Intent = Ext::ExtendedIntentView;

constexpr std::array<std::uint8_t, Event::MaxWireSize> Golden{
    4,3,2,1, 1,0x34,0x12,0,0,0,0,0,0,
    2,0, 0xFE,0xFF,1,2,0,0,1,0,0,0,0, 3,0,2,0,0,0,0,0,0,0,0,
    2,0, 3,0,0,0,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF, 9,0,0,0,0x10,0x27,0,0,0,0,0,0,
};
constexpr std::array<std::uint8_t, Event::MinWireSize> GoldenArray{
    4,3,2,1, 2,0x34,0x12,0x78,0x56,0,0,0,0, 0,0,0,0,
};

struct Capture final : IBufferDispatcher
{
    std::size_t Intents = 0;
    std::size_t Signals = 0;
    std::uint16_t Choice = 0;
    std::int32_t LastSignal = 0;

    bool Dispatch(const MessageView& message, Handle, const ActionTicket*) override
    {
        if (message.MessageId == Intent::MessageId)
        {
            Intent view;
            Ext::ExtendedIntentPrefixChoiceChoice choice;
            REQUIRE(Intent::TryOpen({message.Payload, message.PayloadSize}, view) && view.TryGetChoice(choice));
            if (choice.GetTag() == decltype(choice)::Tag::Number)
                REQUIRE(choice.TryGetNumber(Choice));
            ++Intents;
        }
        else if (message.MessageId == Core::Id::EmitSignal)
        {
            LastSignal = Payload<Core::EmitSignal>(message).Param;
            ++Signals;
        }
        return true;
    }
};

void Setup(World& world, IBufferDispatcher& capture)
{
    const auto fixtures = std::filesystem::path(__FILE__).parent_path() / "fixtures";
    world.Vfs.Scripts["@acceptance/ExtendedTypes.buffer.gen.luau"] =
        ReadTextFile(fixtures / "generated/ExtendedTypes.buffer.gen.luau");
    world.Vfs.Scripts[std::string(Entry)] = ReadTextFile(fixtures / "extended_types.luau");
    Ext::RegisterSchema(world.Vm.GetSchemaRegistry());
    REQUIRE(world.Vm.RegisterHostDispatcher(HostType::Actor, &capture));
    world.Boot();
}

void DispatchStep(World& world, std::uint32_t messages)
{
    world.Begin(messages);
    world.Vm.DispatchOutbound();
    world.Vm.EndStep();
}

void CheckNativeCodec()
{
    Event view;
    REQUIRE(Event::TryOpen(Golden, view));
    REQUIRE(view.ItemsCount() == 2 && view.ParametersCount() == 2);
    Ext::Observation item;
    REQUIRE(view.TryGetItems(0, item) && item.Detail.Code == -2 && item.Subject.Raw == 0x1000002);
    Fixed amount;
    REQUIRE(view.TryFindParameters(9, amount) && amount.Raw == 10000);
    REQUIRE(!view.TryFindParameters(4, amount) && !view.TryGetItems(2, item));
    std::array<std::uint8_t, Event::MaxWireSize + 1> storage{};
    const Ext::ExtendedEventPrefix prefix{0x01020304, Ext::ExtendedEventPrefixChoiceChoice::MakeNumber(0x1234)};
    const std::array<Ext::Observation, 2> items{{
        {{-2, Result::Failed}, {0x1000002}}, {{3, Result::Cancelled}, {}},
    }};
    const std::array<NameId, 2> keys{3, 9};
    const std::array<Fixed, 2> values{{{-1}, {10000}}};
    std::uint16_t written = 0;
    REQUIRE(Event::TryMeasure(prefix, items, keys, values, written) && written == Golden.size());
    REQUIRE(Event::TryWrite(std::span{storage}.subspan(1), prefix, items, keys, values, written));
    REQUIRE(std::equal(Golden.begin(), Golden.end(), storage.begin() + 1));
    REQUIRE(!Event::TryWrite(std::span{storage}.first(1), prefix, items, keys, values, written) && written == 0);
    REQUIRE(!Event::TryMeasure(prefix, items, std::array<NameId, 2>{9, 3}, values, written));
    for (const auto& [offset, replacement] : std::array<std::pair<unsigned, unsigned>, 6>{
             {{4, 255}, {7, 1}, {13, 3}, {37, 3}, {51, 3}, {51, 2}}})
    {
        auto corrupt = Golden;
        corrupt[offset] = static_cast<std::uint8_t>(replacement);
        REQUIRE(!Event::TryOpen(corrupt, view));
    }
    REQUIRE(!Event::TryOpen(std::span{Golden}.first(Golden.size() - 1), view));
    REQUIRE(Event::TryWrite(storage, prefix, {}, {}, {}, written));
    REQUIRE(written == Event::MinWireSize && !Event::TryOpen(std::span{storage}.first(written + 1), view));
}

void CheckContainers()
{
    using Containers = Ext::ExtendedContainersView;
    const Ext::ExtendedContainersPrefix prefix{
        Ext::ExtendedContainersPrefixPickChoice::MakeRecord({-3, Result::Failed}),
    };
    std::array<std::uint8_t, Containers::MaxWireSize> payload{};
    const Containers::PositionsElement positions[]{{1, 2}, {3, 4}};
    const std::array<Handle, 2> subjects{{{1}, {2}}};
    const std::array<std::int16_t, 2> keys{-9, 1};
    const std::array<Ext::Observation, 2> records{{{{-3, Result::Failed}, {}}, {{4, Result::Cancelled}, {}}}};
    std::uint16_t size = 0;
    REQUIRE(Containers::TryWrite(payload, prefix, positions, subjects, keys, records, size));
    REQUIRE(size == payload.size());
    Containers view;
    REQUIRE(Containers::TryOpen(payload, view));
    Containers::PositionsElement position{};
    REQUIRE(view.TryGetPositions(1, position) && position[0] == 3 && position[1] == 4);
    Ext::Observation record;
    REQUIRE(view.TryFindRecords(-9, record) && record.Detail.Code == -3);
    REQUIRE(!Containers::TryMeasure(prefix, positions, std::array<Handle, 2>{{{1}, {0}}}, keys, records, size));
    payload[0] = 0;
    REQUIRE(!Containers::TryOpen(payload, view));
}

void CheckArrayChoice()
{
    using Choice = Ext::ExtendedEventPrefixChoiceChoice;
    const Choice::ArrayValue values{0x1234, 0x5678};
    const Ext::ExtendedEventPrefix prefix{0x01020304, Choice::MakeArray(values)};
    std::array<std::uint8_t, Event::MinWireSize> bytes;
    bytes.fill(0xA5);
    std::uint16_t size = 0;
    REQUIRE(Event::TryWrite(bytes, prefix, {}, {}, {}, size));
    REQUIRE(bytes == GoldenArray && size == bytes.size());
    Event view;
    Choice choice;
    Choice::ArrayValue decoded{};
    REQUIRE(Event::TryOpen(bytes, view) && view.TryGetChoice(choice) && choice.TryGetArray(decoded));
    REQUIRE(decoded[0] == values[0] && decoded[1] == values[1]);

    Capture capture;
    World world;
    Setup(world, capture);
    const auto target = world.Spawn("ExtendedWait");
    world.Step();
    bytes[9] = 1;
    REQUIRE(!Event::TryOpen(bytes, view));
    REQUIRE(world.Vm.WriteInboundRaw(Event::MessageId, target, bytes.data(), size) == BufferStatus::InvalidSchema);
    REQUIRE(world.Vm.WriteInboundRaw(Event::MessageId, target, GoldenArray.data(), size) == BufferStatus::Ok);
    world.Begin(1);
    const auto echoed = FrameReader(world.Vm.GetOutboundView()).Next();
    REQUIRE(echoed.MessageId == Intent::MessageId && echoed.PayloadSize == size);
    REQUIRE(std::equal(GoldenArray.begin(), GoldenArray.end(), echoed.Payload));
    world.Vm.EndStep();
}

void CheckLazyWaitAllocation()
{
    Capture capture;
    World world;
    Setup(world, capture);
    const auto before = world.Vm.GetStats().AllocatedBytes;
    std::array<Handle, 12> targets;
    for (auto& target : targets)
        target = world.Spawn("ExtendedWait", 4);
    world.Step();
    REQUIRE(world.Vm.GetStats().AllocatedBytes - before < 128 * 1024);

    const std::array<std::uint8_t, 2> empty{};
    const std::array<std::uint8_t, 24> full{2, 0, 0xFE, 0xFF, 1, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 2};
    const auto deliver = [&](std::span<const std::uint8_t> bytes, int count) {
        for (const auto target : targets)
            REQUIRE(world.Vm.WriteInboundRaw(Ext::Id::LargeEvent, target, bytes.data(),
                static_cast<std::uint16_t>(bytes.size())) == BufferStatus::Ok);
        DispatchStep(world, static_cast<std::uint32_t>(targets.size()));
        REQUIRE(capture.LastSignal == count);
    };
    const auto beforeEmpty = world.Vm.GetStats().AllocatedBytes;
    deliver(empty, 0);
    std::printf("Lazy wire wait storage: %llu bytes for %zu empty payloads\n",
        static_cast<unsigned long long>(world.Vm.GetStats().AllocatedBytes - beforeEmpty), targets.size());
    REQUIRE(world.Vm.GetStats().AllocatedBytes - beforeEmpty < 32 * 1024);
    deliver(full, 2);
    deliver(empty, 0);
    deliver(full, 2);
    REQUIRE(capture.Signals == targets.size() * 4);
}

void CheckReplayInputPreflight()
{
    Capture capture;
    World world(true);
    world.EnableDeterministicExecution();
    Det::RegisterSchema(world.Vm.GetSchemaRegistry());
    Setup(world, capture);
    const auto script = world.Vm.GetNameTable().Find("ExtendedWait");
    HandleRegistry expected;
    const auto target = expected.Allocate(HostType::Actor, 0, script);
    const Core::EntitySpawned spawn{script, 0, 42, 1};
    const auto raw = reinterpret_cast<const std::uint8_t*>(&spawn);
    const auto producer = ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 1, 1);
    std::array<det::ReplayInput, 3> batch{{
        {Core::Id::EntitySpawned, target, {}, {raw, raw + sizeof(spawn)}},
        {Event::MessageId, target, producer, {GoldenArray.begin(), GoldenArray.end()}},
        {},
    }};
    auto bad = GoldenArray;
    bad[9] = 1;
    Det::DamagedFixed fixed{};
    fixed.Amount.Raw = Fixed::MinRaw - 1;
    const auto fixedBytes = reinterpret_cast<const std::uint8_t*>(&fixed);
    REQUIRE(world.Vm.WriteInboundRaw(Det::Id::DamagedFixed, target, fixedBytes, sizeof(fixed), producer) ==
        BufferStatus::InvalidSchema);
    const std::array<det::ReplayInput, 4> invalid{{
        {Event::MessageId, target, producer, {bad.begin(), bad.end()}},
        {Det::Id::DamagedFixed, target, producer, {fixedBytes, fixedBytes + sizeof(fixed)}},
        {Event::MessageId, target, producer, {0}},
        {Intent::MessageId, target, producer, {GoldenArray.begin(), GoldenArray.end()}},
    }};
    std::string error;
    for (const auto& input : invalid)
    {
        batch.back() = input;
        REQUIRE(!det::ApplyReplayInputs(world.Vm, batch, error) && error.starts_with("Invalid replay input"));
        REQUIRE(!world.Vm.GetHandleRegistry().IsValidExact(target));
    }
    world.Begin(0);
    FrameReader(world.Vm.GetInboundView()).ExpectEnd();
    world.Vm.EndStep();
    REQUIRE(det::ApplyReplayInputs(world.Vm, std::span{batch}.first(2), error));
    REQUIRE(world.Vm.GetHandleRegistry().IsValidExact(target));
    world.Begin(0);
    FrameReader inbound(world.Vm.GetInboundView());
    REQUIRE(inbound.Next().MessageId == Core::Id::EntitySpawned);
    REQUIRE(inbound.Next().MessageId == Event::MessageId);
    inbound.ExpectEnd();
    world.Vm.EndStep();
}

void CheckStagingAndWaits()
{
    Capture capture;
    World world;
    Setup(world, capture);
    const Handle first = world.Spawn("ExtendedWait", 1);
    const Handle second = world.Spawn("ExtendedWait", 1);
    world.Step();
    const std::array<std::uint8_t, Event::MinWireSize> empty{1};
    auto bad = Golden;
    bad[4] = 255;
    auto& staging = world.Vm.GetInboundStaging();
    REQUIRE(staging.PushEvent(0, Event::MessageId, first, {bad.data(), bad.size()}) == BufferStatus::Ok);
    constexpr unsigned frames = 500;
    std::uint64_t warmedBytes = 0;
    for (unsigned frame = 2; frame <= frames + 1; ++frame)
    {
        if (frame == 20)
            warmedBytes = world.Vm.GetStats().AllocatedBytes;
        for (Handle target : {first, second})
        {
            const bool full = (frame + target.GetEntityId()) % 2 != 0;
            const BufferSlice bytes = full ? BufferSlice{Golden.data(), Golden.size()} : BufferSlice{empty.data(), empty.size()};
            REQUIRE(staging.PushEvent(0, Event::MessageId, target, bytes) == BufferStatus::Ok);
        }
        DispatchStep(world, 2);
    }
    REQUIRE(capture.Signals == frames * 2);
    REQUIRE(world.Vfs.Log.find("Dropped invalid staged input") != std::string::npos);
    REQUIRE(world.Vm.GetStats().AllocatedBytes - warmedBytes < (frames - 19) * 1024);

    REQUIRE(staging.PushEvent(0, Event::MessageId, first, {empty.data(), empty.size()}) == BufferStatus::Ok);
    REQUIRE(staging.Drain(nullptr, [](void*, MessageView, ProducerKey) { return BufferStatus::OutOfMemory; },
        nullptr) == BufferStatus::OutOfMemory);
    unsigned delivered = 0;
    REQUIRE(staging.Drain(&delivered, [](void* context, MessageView message, ProducerKey) {
        REQUIRE(message.PayloadSize == Event::MinWireSize);
        ++*static_cast<unsigned*>(context);
        return BufferStatus::Ok;
    }, nullptr) == BufferStatus::Ok && delivered == 1);
}

void CheckNestedAuthorization()
{
    struct Probe
    {
        Handle Owner;
        Handle Goal;
        std::uint32_t Token = 0;
        unsigned Calls = 0;
    } probe;
    Capture capture;
    World world;
    RuntimePolicy policy;
    policy.UserData = &probe;
    policy.AuthorizeIntent = [](void* data, const IntentAuthorizationContext& request) -> std::int32_t {
        if (request.MessageId != Intent::MessageId)
            return 1;
        auto& state = *static_cast<Probe*>(data);
        REQUIRE(request.HasAsyncToken && request.Subject == state.Owner);
        Intent view;
        Ext::ExtendedIntentPrefixChoiceChoice choice;
        Handle selected;
        Ext::Observation first, second;
        REQUIRE(Intent::TryOpen({request.Payload, request.PayloadSize}, view));
        REQUIRE(view.TryGetToken(state.Token) && state.Token != 0);
        REQUIRE(view.TryGetChoice(choice) && choice.TryGetEntity(selected) && selected == state.Goal);
        REQUIRE(view.ItemsCount() == 2 && view.TryGetItems(0, first) && view.TryGetItems(1, second));
        REQUIRE(first.Subject.Raw == state.Goal.Raw && second.Subject.Raw == state.Owner.Raw);
        ++state.Calls;
        return 0;
    };
    REQUIRE(world.Vm.SetPolicy(policy));
    Setup(world, capture);
    probe.Owner = world.Spawn("ExtendedWait", 2);
    const auto previous = world.Spawn("ExtendedWait");
    world.Step();
    const Handle goalId{previous.GetEntityId()};
    const Ext::ExtendedEventPrefix prefix{1, Ext::ExtendedEventPrefixChoiceChoice::MakeEntity(goalId)};
    const std::array<Ext::Observation, 2> items{{
        {{1, Result::Succeeded}, goalId}, {{2, Result::Succeeded}, {probe.Owner.GetEntityId()}},
    }};
    std::array<std::uint8_t, Event::MaxWireSize> bytes{};
    std::uint16_t size = 0;
    REQUIRE(Event::TryWrite(bytes, prefix, items, {}, {}, size));
    // The event only carried logical IDs. Both nested occurrences must resolve after a handoff.
    probe.Goal = world.Rebind(previous, HostType::Mass, Handoff::Cancel);
    REQUIRE(world.Vm.WriteInboundRaw(Event::MessageId, probe.Owner, bytes.data(), size) == BufferStatus::Ok);
    world.Begin(0);
    ActionTicket ticket;
    REQUIRE(probe.Calls == 1 && world.Vm.GetResourceStats().IntentDenials == 1);
    REQUIRE(world.Vm.AcquireActionTicket(0, ticket) != LF_TICKET_OK);
    const auto visible = world.Vm.GetOutboundView();
    FrameReader(visible).ExpectEnd();
    const auto header = ReadUnaligned<FrameHeader>(visible.Data);
    REQUIRE(header.MessageCount == 0 && header.PayloadBytes == 0);
    world.Vm.DispatchOutbound();
    world.Vm.EndStep();

    world.Begin(1);
    ExpectInbound(world, {Core::Id::ActionDone});
    const auto message = FrameReader(RuntimeTestAccess::Inbound(world.Vm)).Next();
    const auto done = Payload<Core::ActionDone>(message);
    REQUIRE(message.Target == probe.Owner && done.Token == probe.Token);
    REQUIRE(done.Result == Result::Failed && done.HostEpoch == 1);
    world.Vm.DispatchOutbound();
    world.Vm.EndStep();
    world.Begin(0);
    ExpectInbound(world, {});
    world.Vm.EndStep();
    REQUIRE(capture.Intents == 0 && capture.Signals == 1 && capture.LastSignal == int(Result::Failed));
}

void CheckExpiredAndOverflow()
{
    Capture capture;
    World world;
    Setup(world, capture);
    const auto target = world.Spawn("ExtendedWait", 2);
    world.Step();
    auto expired = Golden;
    expired[4] = 7;
    std::fill_n(expired.data() + 5, 8, std::uint8_t{0});
    expired[5] = 0x44;
    expired[8] = 0x01;
    std::fill_n(expired.data() + 18, 8, std::uint8_t{0});
    REQUIRE(world.Vm.WriteInboundRaw(Event::MessageId, target, expired.data(), static_cast<std::uint16_t>(expired.size()))
        == BufferStatus::Ok);
    world.Begin(1);
    ActionTicket invalid;
    REQUIRE(world.Vm.AcquireActionTicket(0, invalid) == LF_TICKET_INVALID);
    world.Vm.EndStep();
    DispatchStep(world, 1);
    REQUIRE(capture.Intents == 0 && capture.Signals == 1 && capture.LastSignal == int(Result::Failed));

    const auto valid = world.Spawn("ExtendedWait", 0);
    world.Step();
    auto shortChoice = Golden;
    // Use only optional null payload handles. The padded short choice must never be visited.
    std::fill_n(shortChoice.data() + 18, 8, std::uint8_t{0});
    REQUIRE(world.Vm.WriteInboundRaw(Event::MessageId, valid, shortChoice.data(), static_cast<std::uint16_t>(shortChoice.size()))
        == BufferStatus::Ok);
    world.Begin(1);
    const auto decoded = FrameReader(world.Vm.GetOutboundView()).Next();
    REQUIRE(decoded.PayloadSize == shortChoice.size() &&
        std::equal(shortChoice.begin(), shortChoice.end(), decoded.Payload));
    world.Vm.DispatchOutbound();
    world.Vm.EndStep();
    REQUIRE(capture.Intents == 1 && capture.Choice == 0x1234);

    Capture limitedCapture;
    World limited;
    limited.Config.MaxBufferBytes = 96;
    Setup(limited, limitedCapture);
    const auto limitedTarget = limited.Spawn("ExtendedWait", 3);
    limited.Step();
    // A preceding signal leaves enough space for another signal, but not for the extended intent.
    std::array<std::uint8_t, Event::MaxWireSize> bytes = Golden;
    constexpr std::uint16_t size = Event::MinWireSize + 2 * 11 + 12;
    bytes[37] = 1;
    REQUIRE(limited.Vm.WriteInboundRaw(Event::MessageId, limitedTarget, bytes.data(), size) == BufferStatus::Ok);
    DispatchStep(limited, 2);
    REQUIRE(limitedCapture.Intents == 0 && limitedCapture.Signals == 2 && limitedCapture.LastSignal == 0);
}

void CheckDeterministicStagingRetry()
{
    Capture capture;
    World world;
    bool allowAllocation = true;
    world.Config.InboundAllocation = {
        [](void* context, std::size_t) noexcept { return *static_cast<const bool*>(context); }, &allowAllocation,
    };
    world.EnableDeterministicExecution();
    Setup(world, capture);
    const auto target = world.Spawn("ExtendedWait");
    world.Step();
    const auto firstHash = world.Vm.GetLastFrameHash();
    const std::array<std::uint8_t, Event::MinWireSize> payload{1};
    REQUIRE(world.Vm.GetInboundStaging().PushEvent(0, Event::MessageId, target, {payload.data(), payload.size()},
        ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 1, 1)) == BufferStatus::Ok);
    allowAllocation = false;
    REQUIRE(world.Vm.BeginStep(world.LogicDt, 2).Status == StepStatus::Busy);
    REQUIRE(world.Vm.GetLastFrameHash() == firstHash && !world.Vm.GetOutboundView().Data);
    allowAllocation = true;
    DispatchStep(world, 1);
    REQUIRE(capture.Intents == 1);
}

void CheckMapReplay()
{
    Capture firstCapture, secondCapture;
    World first, second;
    first.EnableDeterministicExecution();
    second.EnableDeterministicExecution();
    Setup(first, firstCapture);
    Setup(second, secondCapture);
    const auto target = first.Spawn("ExtendedWait");
    REQUIRE(target == second.Spawn("ExtendedWait"));
    first.Step();
    second.Step();
    for (std::uint32_t frame = 2; frame <= 10001; ++frame)
    {
        det::ReplayFrame recorded;
        recorded.FrameIndex = frame;
        auto payload = Golden;
        std::memcpy(payload.data(), &frame, sizeof(frame));
        std::fill_n(payload.data() + 18, 8, std::uint8_t{0});
        const auto producer = ProducerKey::Make(ProducerDomain::LockstepPlayerInput, 1, frame);
        REQUIRE(first.Vm.WriteInboundRaw(Event::MessageId, target, payload.data(), Event::MaxWireSize, producer)
            == BufferStatus::Ok);
        recorded.Inputs.push_back({Event::MessageId, target, producer, {payload.begin(), payload.end()}});
        first.Begin(1);
        const auto inbound = first.Vm.GetInboundView();
        const auto outbound = first.Vm.GetOutboundView();
        recorded.Inbound.assign(inbound.Data, inbound.Data + inbound.Size);
        recorded.Outbound.assign(outbound.Data, outbound.Data + outbound.Size);
        first.Vm.DispatchOutbound();
        first.Vm.EndStep();
        recorded.ExpectedFrameHash = first.Vm.GetLastFrameHash();
        std::string error;
        REQUIRE(det::ValidateReplayFrame(recorded, first.Vm.GetSchemaRegistry(), error));
        REQUIRE(det::ApplyReplayInputs(second.Vm, recorded.Inputs, error));
        DispatchStep(second, 1);
        REQUIRE(second.Vm.GetLastFrameHash() == recorded.ExpectedFrameHash);
    }
    REQUIRE(firstCapture.Intents == 10000 && secondCapture.Intents == 10000);
}
}

void ExtendedTypesAndStrictReject()
{
    CheckNativeCodec();
    CheckContainers();
    CheckArrayChoice();
    CheckLazyWaitAllocation();
    CheckReplayInputPreflight();
    CheckStagingAndWaits();
    CheckNestedAuthorization();
    CheckExpiredAndOverflow();
    CheckDeterministicStagingRetry();
    CheckMapReplay();
}
}

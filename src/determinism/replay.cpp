// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/replay.hpp"

#include "wire_io.hpp"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>

namespace lf::det
{
namespace
{
namespace Core = gen::Core;
using detail::Reader;
using detail::Writer;
using Bytes = std::span<const std::uint8_t>;
constexpr std::size_t MaxWirePayload = UINT16_MAX;
constexpr std::size_t MinFrameRecordBytes = 28;
constexpr std::size_t MinInputSize = 26;

bool Fail(std::string& error, std::string message)
{
    error = std::move(message);
    return false;
}

bool ValidText(std::string_view value)
{
    return !value.empty() && value.size() <= 4096 && value.find('\0') == std::string_view::npos;
}

bool ValidHeader(const ReplayHeader& header)
{
    return ValidText(header.RuntimeVersion) && header.FixedDtMs != 0 && !header.EnabledModules.empty() &&
        header.EnabledModules.size() <= UINT16_MAX &&
        std::all_of(header.EnabledModules.begin(), header.EnabledModules.end(), ValidText) &&
        std::is_sorted(header.EnabledModules.begin(), header.EnabledModules.end()) &&
        std::adjacent_find(header.EnabledModules.begin(), header.EnabledModules.end()) == header.EnabledModules.end();
}

bool IsDebug(std::uint16_t id)
{
    return id >= 0x00f0 && id <= 0x00ff;
}

bool ValidateReplayInputs(std::span<const ReplayInput> inputs, const SchemaRegistry& schema, std::string& error)
{
    for (const auto& input : inputs)
    {
        const auto* meta = schema.FindMessageMeta(input.MessageId);
        if (!meta || meta->Dir != BufferDir::Inbound ||
            !meta->AcceptsPayload(input.Payload.data(), input.Payload.size()))
            return Fail(error, "Invalid replay input MessageId=" + std::to_string(input.MessageId) +
                " EntityId=" + std::to_string(input.Target.GetEntityId()));
    }
    return true;
}

struct RawMessage
{
    MessageHeader Header;
    Bytes Wire;
};

bool ReadWireFrame(Bytes bytes, BufferDir direction, std::uint32_t frame, const SchemaRegistry* schema,
    std::vector<RawMessage>& messages)
{
    if (bytes.size() < sizeof(FrameHeader))
        return false;
    const auto header = ReadUnaligned<FrameHeader>(bytes.data());
    bytes = bytes.subspan(sizeof(FrameHeader));
    const auto expectedFlags = direction == BufferDir::Inbound ? FrameHeader::SortedFlag : FrameHeader::DirectionFlag;
    if (header.Magic != FrameHeader::ExpectedMagic || header.WireVersion != FrameHeader::ExpectedWireVersion ||
        (header.Flags & ~FrameHeader::DebugFlag) != expectedFlags || header.Reserved != 0 ||
        header.FrameIndex != frame || header.PayloadBytes != bytes.size() ||
        header.MessageCount > bytes.size() / sizeof(MessageHeader) || (schema &&
            ((std::uint64_t{header.SchemaHashHi} << 32) | header.SchemaHashLo) != schema->GetCombinedHash()))
        return false;
    messages.clear();
    for (std::uint32_t index = 0; index < header.MessageCount; ++index)
    {
        if (bytes.size() < sizeof(MessageHeader))
            return false;
        const auto message = ReadUnaligned<MessageHeader>(bytes.data());
        const auto size = sizeof(message) + message.PayloadSize;
        if (size > bytes.size())
            return false;
        if (schema)
        {
            const auto* meta = schema->FindMessageMeta(message.MessageId);
            if (!meta || meta->Dir != direction ||
                !meta->AcceptsPayload(bytes.data() + sizeof(message), message.PayloadSize))
                return false;
        }
        messages.push_back({message, bytes.first(size)});
        bytes = bytes.subspan(size);
    }
    return bytes.empty();
}

void PutState(Writer& writer, const RngState& state)
{
    for (const auto word : state)
        writer.Put(word);
}

bool GetState(Reader& reader, RngState& state)
{
    for (auto& word : state)
        if (!reader.Get(word))
            return false;
    return state != RngState{};
}

bool WriteCheckpointAllowed(const ReplayHeader& header, const ReplayFrame& frame)
{
    return frame.Checkpoint.empty() || (header.CheckpointInterval != 0 &&
        frame.FrameIndex % header.CheckpointInterval == 0);
}

void PrintState(std::ostream& out, const RngState& state)
{
    for (const auto word : state)
        out << ' ' << std::hex << std::setw(16) << std::setfill('0') << word;
    out << std::dec << '\n';
}

using EntityMessages = std::map<std::uint64_t, std::vector<Bytes>>;

void PrintMessage(std::ostream& out, const RawMessage& msg)
{
    const auto target = msg.Header.GetTarget();
    out << "MessageId=0x" << std::hex << std::setw(4) << std::setfill('0')
        << msg.Header.MessageId << std::dec << " EntityId=" << target.GetEntityId()
        << " Handle=0x" << std::hex << std::setw(16) << target.Raw << std::dec
        << " PayloadSize=" << msg.Header.PayloadSize << " Payload=";
    for (const auto byte : msg.Wire.subspan(sizeof(MessageHeader)))
        out << std::hex << std::setw(2) << unsigned(byte);
    out << std::dec << '\n';
}

EntityMessages PrintMessages(std::ostream& out, std::string_view label, Bytes bytes, BufferDir dir,
    std::uint32_t frame, std::vector<RawMessage>* hashed = nullptr)
{
    out.write(label.data(), static_cast<std::streamsize>(label.size()));
    out.put('\n');
    std::vector<RawMessage> messages;
    if (!ReadWireFrame(bytes, dir, frame, nullptr, messages))
    {
        out << "  [invalid or unavailable frame]\n";
        return {};
    }
    EntityMessages entities;
    std::size_t index = 0;
    for (const auto& msg : messages)
    {
        out << "  [" << index++ << "] ";
        PrintMessage(out, msg);
        if (!IsDebug(msg.Header.MessageId))
        {
            entities[msg.Header.GetTarget().GetEntityId()].push_back(msg.Wire);
            if (hashed)
                hashed->push_back(msg);
        }
    }
    return entities;
}

void FindDifferences(const EntityMessages& expected, const EntityMessages& actual,
    std::map<std::uint64_t, unsigned>& differences, unsigned direction)
{
    for (const auto& [id, messages] : expected)
    {
        const auto found = actual.find(id);
        if (found == actual.end() || !std::equal(messages.begin(), messages.end(),
            found->second.begin(), found->second.end(), [](Bytes lhs, Bytes rhs) { return std::ranges::equal(lhs, rhs); }))
            differences[id] |= direction;
    }
    for (const auto& entry : actual)
        if (!expected.contains(entry.first))
            differences[entry.first] |= direction;
}
}

bool ValidateReplayHeader(const ReplayHeader& recorded, const ReplayHeader& local, std::string& error)
{
    if (!ValidHeader(recorded) || !ValidHeader(local))
        return Fail(error, "Invalid replay header");
    if (recorded.RuntimeVersion != local.RuntimeVersion)
        return Fail(error, "RuntimeVersion mismatch");
    if (recorded.ScriptBundleHash != local.ScriptBundleHash)
        return Fail(error, "ScriptBundleHash mismatch");
    if (recorded.EnabledModules != local.EnabledModules || recorded.CombinedSchemaHash != local.CombinedSchemaHash)
        return Fail(error, "EnabledModules or CombinedSchemaHash mismatch");
    if (recorded.PolicyHash != local.PolicyHash)
        return Fail(error, "PolicyHash mismatch");
    if (recorded.ActionCatalogHash != local.ActionCatalogHash)
        return Fail(error, "ActionCatalogHash mismatch");
    if (recorded.MatchSeed != local.MatchSeed || recorded.FixedDtMs != local.FixedDtMs)
        return Fail(error, "MatchSeed or FixedDtMs mismatch");
    error.clear();
    return true;
}

bool EncodeReplay(const ReplayRecording& recording, std::vector<std::uint8_t>& bytes, std::string& error)
{
    const auto& header = recording.Header;
    if (!ValidHeader(header) || recording.Frames.empty() || recording.Frames.size() > UINT32_MAX)
        return Fail(error, "Invalid replay header or frame count");
    Writer writer;
    writer.Put(ReplayMagic);
    writer.Put(ReplayFormatVersion);
    writer.Text(header.RuntimeVersion);
    writer.Put(header.ScriptBundleHash);
    writer.Put(static_cast<std::uint16_t>(header.EnabledModules.size()));
    for (const auto& module : header.EnabledModules)
        writer.Text(module);
    writer.Put(header.CombinedSchemaHash);
    writer.Put(header.ActionCatalogHash);
    writer.Put(header.MatchSeed);
    writer.Put(header.FixedDtMs);
    writer.Put(header.CheckpointInterval);
    writer.Put(header.PolicyHash);
    writer.Put(static_cast<std::uint32_t>(recording.Frames.size()));
    std::optional<std::uint32_t> previous;
    for (const auto& frame : recording.Frames)
    {
        if ((previous && static_cast<std::int32_t>(frame.FrameIndex - *previous) <= 0) || frame.Inputs.size() > UINT32_MAX ||
            frame.Inbound.size() > detail::MaxReplayBlock || frame.Outbound.size() > detail::MaxReplayBlock ||
            frame.Checkpoint.size() > detail::MaxReplayBlock || !WriteCheckpointAllowed(header, frame))
            return Fail(error, "Invalid replay record at frame " + std::to_string(frame.FrameIndex));
        previous = frame.FrameIndex;
        writer.Put(frame.FrameIndex);
        writer.Put(frame.ExpectedFrameHash);
        writer.Put(static_cast<std::uint32_t>(frame.Inputs.size()));
        for (const auto& input : frame.Inputs)
        {
            if (input.Payload.size() > MaxWirePayload)
                return Fail(error, "Replay input exceeds wire payload limit");
            writer.Put(input.MessageId);
            writer.Put(input.Target.Raw);
            writer.Put(input.Producer.ProducerId);
            writer.Put(input.Producer.LocalSeq);
            writer.Block(input.Payload);
        }
        writer.Block(frame.Inbound);
        writer.Block(frame.Outbound);
        writer.Block(frame.Checkpoint);
    }
    bytes = std::move(writer.Bytes);
    error.clear();
    return true;
}

bool DecodeReplay(Bytes bytes, ReplayRecording& recording, std::string& error)
{
    Reader reader(bytes);
    ReplayRecording decoded;
    auto& header = decoded.Header;
    std::uint32_t magic = 0;
    std::uint16_t version = 0, moduleCount = 0;
    if (!reader.Get(magic) || magic != ReplayMagic)
        return Fail(error, "Invalid replay Magic");
    if (!reader.Get(version) || (version != 1 && version != ReplayFormatVersion))
        return Fail(error, "Unsupported replay FormatVersion");
    if (!reader.Text(header.RuntimeVersion) || !reader.Get(header.ScriptBundleHash) || !reader.Get(moduleCount))
        return Fail(error, "Truncated replay header");
    for (std::uint16_t i = 0; i < moduleCount; ++i)
    {
        std::string module;
        if (!reader.Text(module))
            return Fail(error, "Invalid EnabledModules");
        header.EnabledModules.push_back(std::move(module));
    }
    std::uint32_t frameCount = 0;
    if (!reader.Get(header.CombinedSchemaHash) || !reader.Get(header.ActionCatalogHash) ||
        !reader.Get(header.MatchSeed) || !reader.Get(header.FixedDtMs) || !reader.Get(header.CheckpointInterval) ||
        (version >= 2 && !reader.Get(header.PolicyHash)) || !ValidHeader(header) || !reader.Get(frameCount) || frameCount == 0 ||
        frameCount > reader.Rest.size() / MinFrameRecordBytes)
        return Fail(error, "Invalid replay header or frame count");
    std::optional<std::uint32_t> previous;
    for (std::uint32_t i = 0; i < frameCount; ++i)
    {
        ReplayFrame frame;
        std::uint32_t inputCount = 0;
        if (!reader.Get(frame.FrameIndex) || (previous && static_cast<std::int32_t>(frame.FrameIndex - *previous) <= 0) ||
            !reader.Get(frame.ExpectedFrameHash) ||
            !reader.Get(inputCount) || inputCount > reader.Rest.size() / MinInputSize)
            return Fail(error, "Invalid replay frame metadata");
        previous = frame.FrameIndex;
        for (std::uint32_t j = 0; j < inputCount; ++j)
        {
            ReplayInput input;
            if (!reader.Get(input.MessageId) || !reader.Get(input.Target.Raw) || !reader.Get(input.Producer.ProducerId) ||
                !reader.Get(input.Producer.LocalSeq) || !reader.Block(input.Payload, MaxWirePayload))
                return Fail(error, "Invalid replay input at frame " + std::to_string(frame.FrameIndex));
            frame.Inputs.push_back(std::move(input));
        }
        if (!reader.Block(frame.Inbound) || !reader.Block(frame.Outbound) || !reader.Block(frame.Checkpoint) ||
            !WriteCheckpointAllowed(header, frame))
            return Fail(error, "Invalid replay blocks at frame " + std::to_string(frame.FrameIndex));
        decoded.Frames.push_back(std::move(frame));
    }
    if (!reader.Rest.empty())
        return Fail(error, "Unexpected trailing replay bytes");
    recording = std::move(decoded);
    error.clear();
    return true;
}

bool ApplyReplayInputs(Runtime& runtime, std::span<const ReplayInput> inputs, std::string& error)
{
    if (!ValidateReplayInputs(inputs, runtime.GetSchemaRegistry(), error))
        return false;
    for (const auto& input : inputs)
    {
        const MessageView message{input.MessageId, static_cast<std::uint16_t>(input.Payload.size()),
            input.Target, input.Payload.data()};
        bool accepted = false;
        if (const auto spawn = message.ReadAs<Core::EntitySpawned>())
        {
            accepted = spawn->HostEpoch == 1 && input.Producer.LocalSeq == 0 && !input.Target.IsZero() &&
                runtime.CreateEntity(input.Target.GetHostType(), spawn->Script, spawn->SpawnFlags, 0, spawn->Seed) == input.Target;
        }
        else if (const auto despawn = message.ReadAs<Core::EntityDespawned>())
            accepted = input.Producer.LocalSeq == 0 && runtime.DestroyEntity(input.Target, despawn->Reason);
        else if (const auto migrate = message.ReadAs<Core::HostMigrated>())
        {
            const auto current = runtime.GetHandleRegistry().ResolveById(input.Target.GetEntityId());
            ActionTicket replacement;
            bool issued = false;
            Handle rebound;
            std::uint16_t epoch = 0;
            accepted = input.Producer.LocalSeq == 0 && current.HostEpoch == migrate->PrevEpoch &&
                static_cast<std::uint8_t>(current.Handle.GetHostType()) == migrate->PrevHost &&
                runtime.Rebind(current.Handle, static_cast<HostType>(migrate->NewHost), 0, migrate->HandoffPolicy,
                    rebound, epoch, replacement, issued) && rebound == input.Target && epoch == migrate->NewEpoch;
        }
        else
            accepted = runtime.WriteInboundRaw(message.MessageId, message.Target, message.Payload,
                message.PayloadSize, input.Producer) == BufferStatus::Ok;
        if (!accepted)
            return Fail(error, "Rejected replay input MessageId=" + std::to_string(input.MessageId) +
                " EntityId=" + std::to_string(input.Target.GetEntityId()));
    }
    error.clear();
    return true;
}

std::vector<std::uint8_t> CaptureCheckpoint(const Runtime& runtime, std::uint32_t frameIndex)
{
    RngState global{};
    std::uint64_t frameHash = 0;
    const auto* sim = runtime.GetDeterministicSim();
    if (!sim || !runtime.GetGlobalRngState(global) || !runtime.GetFrameHash(frameIndex, frameHash) ||
        frameHash != runtime.GetLastFrameHash())
        return {};
    const auto simState = sim->SaveState();
    if (simState.empty() || simState.size() > detail::MaxReplayBlock)
        return {};
    Writer writer;
    writer.Put(frameIndex);
    writer.Put(frameHash);
    PutState(writer, global);
    const auto ids = runtime.GetEntityRngIds();
    writer.Put(static_cast<std::uint32_t>(ids.size()));
    for (const auto id : ids)
    {
        RngState state{};
        if (!runtime.GetEntityRngState(id, state))
            return {};
        writer.Put(id);
        PutState(writer, state);
    }
    writer.Block(simState);
    if (runtime.GetPolicyHash()) writer.Put(runtime.GetPolicyHash());
    writer.Put(Fnv1a64({writer.Bytes.data(), writer.Bytes.size()}));
    return std::move(writer.Bytes);
}

bool RestoreCheckpoint(Runtime& runtime, std::uint32_t frameIndex, Bytes bytes)
{
    auto* sim = runtime.GetDeterministicSim();
    if (!sim || bytes.size() < sizeof(std::uint64_t))
        return false;
    const auto body = bytes.first(bytes.size() - sizeof(std::uint64_t));
    if (Fnv1a64({body.data(), body.size()}) != ReadUnaligned<std::uint64_t>(bytes.data() + body.size()))
        return false;
    Reader reader(body);
    std::uint32_t index = 0, count = 0;
    std::uint64_t hash = 0, runtimeHash = 0;
    RngState global{};
    const auto ids = runtime.GetEntityRngIds();
    if (!reader.Get(index) || index != frameIndex || !reader.Get(hash) ||
        !runtime.GetFrameHash(index, runtimeHash) || hash != runtimeHash || hash != runtime.GetLastFrameHash() ||
        !GetState(reader, global) || !reader.Get(count) || count != ids.size())
        return false;
    std::vector<RngState> states(count);
    for (std::size_t i = 0; i < ids.size(); ++i)
    {
        std::uint64_t id = 0;
        if (!reader.Get(id) || id != ids[i] || !GetState(reader, states[i]))
            return false;
    }
    Bytes simState;
    std::uint64_t policyHash = 0;
    if (!reader.Block(simState) || (!reader.Rest.empty() && !reader.Get(policyHash)) ||
        !reader.Rest.empty() || policyHash != runtime.GetPolicyHash() || !sim->LoadState(simState))
        return false;
    runtime.SetGlobalRngState(global);
    for (std::size_t i = 0; i < ids.size(); ++i)
        runtime.SetEntityRngState(ids[i], states[i]);
    return true;
}

struct ReplayCheckpointAccess
{
    struct Receipt
    {
        Handle Target;
        ProducerKey Producer;
        std::uint32_t Token = 0;
        std::uint16_t Epoch = 0;
        std::uint8_t Result = 0;
    };

    static std::vector<std::uint8_t> SaveNative(const Runtime& runtime)
    {
        if (!runtime.IsOwner() || runtime.m_Phase != Runtime::FramePhase::Idle || !runtime.m_DeterministicSim ||
            runtime.m_PendingRngDespawns != 0)
            return {};
        const auto& inbound = *runtime.m_Inbound;
        if (inbound.m_EventHead != inbound.m_EventEnd)
            return {};
        const auto& handles = runtime.m_Handles;
        Writer writer;
        writer.Put(runtime.m_ControlSequence);
        writer.Put(std::bit_cast<std::uint64_t>(runtime.m_LogicalTime));
        writer.Put(handles.m_FreeHead);
        writer.Put(static_cast<std::uint32_t>(handles.m_Slots.size()));
        for (const auto& slot : handles.m_Slots)
        {
            writer.Put(slot.Generation);
            writer.Put(slot.NextFree);
            writer.Put(static_cast<std::uint8_t>(slot.Type));
            writer.Put(slot.HostEpoch);
            writer.Put(slot.HostUserData);
            writer.Put(slot.ScriptName);
            const auto& action = slot.Action;
            writer.Put(action.ActiveToken);
            writer.Put(action.ActiveHandle.Raw);
            writer.Put(action.ActiveEpoch);
            writer.Put(action.LastDispatchedEpoch);
            writer.Put(static_cast<std::uint8_t>(unsigned(action.bCompleted) |
                (unsigned(action.bTerminalDeliveredToLuau) << 1) | (unsigned(action.bCancelledByScript) << 2)));
        }
        writer.Put(static_cast<std::uint32_t>(inbound.m_ControlCount));
        for (std::size_t i = 0; i < inbound.m_ControlCount; ++i)
        {
            const auto& control = inbound.m_PendingControlQueue[(inbound.m_ControlHead + i) % inbound.m_ControlCapacity];
            if (control.Header.MessageId != Core::Id::ActionDone)
                return {};
            const auto payload = ReadUnaligned<Core::ActionDone>(control.Payload);
            writer.Put(control.Header.GetTarget().Raw);
            writer.Put(control.Producer.ProducerId);
            writer.Put(control.Producer.LocalSeq);
            writer.Put(payload.Token);
            writer.Put(payload.HostEpoch);
            writer.Put(static_cast<std::uint8_t>(payload.Result));
        }
        return std::move(writer.Bytes);
    }

    static bool ReadHandles(Reader& reader, HandleRegistry& handles)
    {
        constexpr std::size_t SlotBytes = 40;
        std::uint32_t count = 0, freeCount = 0;
        if (!reader.Get(handles.m_FreeHead) || !reader.Get(count) || count > HandleRegistry::NoFreeSlot ||
            count > reader.Rest.size() / SlotBytes)
            return false;
        handles.m_Slots.resize(count);
        for (std::uint32_t i = 0; i < count; ++i)
        {
            auto& slot = handles.m_Slots[i];
            auto& action = slot.Action;
            std::uint8_t type = 0, flags = 0;
            if (!reader.Get(slot.Generation) || slot.Generation == 0 || slot.Generation > Handle::IndexMask ||
                !reader.Get(slot.NextFree) || !reader.Get(type) || !reader.Get(slot.HostEpoch) ||
                !reader.Get(slot.HostUserData) || !reader.Get(slot.ScriptName) || !reader.Get(action.ActiveToken) ||
                !reader.Get(action.ActiveHandle.Raw) || !reader.Get(action.ActiveEpoch) ||
                !reader.Get(action.LastDispatchedEpoch) || !reader.Get(flags) || flags > 7)
                return false;
            slot.Type = static_cast<HostType>(type);
            action.bCompleted = (flags & 1) != 0;
            action.bTerminalDeliveredToLuau = (flags & 2) != 0;
            action.bCancelledByScript = (flags & 4) != 0;
            if (slot.Type == HostType::Invalid)
                ++freeCount;
            else if (slot.NextFree != HandleRegistry::NoFreeSlot || slot.HostEpoch == 0 || slot.ScriptName == 0)
                return false;
            const auto id = (std::uint64_t{slot.Generation} << 24) | i;
            if (!action.ActiveHandle.IsZero() && action.ActiveHandle.GetEntityId() != id)
                return false;
        }
        auto index = handles.m_FreeHead;
        for (std::uint32_t i = 0; i < freeCount; ++i)
        {
            if (index >= count || handles.m_Slots[index].Type != HostType::Invalid)
                return false;
            index = handles.m_Slots[index].NextFree;
        }
        return index == HandleRegistry::NoFreeSlot;
    }

    static bool Restore(Runtime& runtime, std::uint32_t frame, std::uint64_t hash, Bytes native, Bytes state)
    {
        if (!runtime.IsOwner() || runtime.m_State != RuntimeState::Running || !runtime.m_DeterministicSim ||
            runtime.m_Phase != Runtime::FramePhase::Idle || runtime.m_HasFrame || !runtime.m_Handles.m_Slots.empty())
            return false;
        auto& inbound = *runtime.m_Inbound;
        if (inbound.m_ControlCount != 0 || inbound.m_EventHead != inbound.m_EventEnd)
            return false;
        Reader reader(native);
        HandleRegistry handles;
        std::uint64_t sequence = 0, timeBits = 0;
        std::uint32_t count = 0;
        if (!reader.Get(sequence) || !reader.Get(timeBits) || !ReadHandles(reader, handles) ||
            !reader.Get(count) || count > inbound.m_ControlCapacity)
            return false;
        const auto time = std::bit_cast<double>(timeBits);
        if (!std::isfinite(time) || time < 0)
            return false;
        std::vector<Receipt> receipts(count);
        for (auto& receipt : receipts)
        {
            if (!reader.Get(receipt.Target.Raw) || handles.ResolveById(receipt.Target.GetEntityId()).Handle.IsZero() ||
                !reader.Get(receipt.Producer.ProducerId) || !reader.Get(receipt.Producer.LocalSeq) ||
                inbound.ValidateInput(Core::ActionDone::WireSize, receipt.Producer) != BufferStatus::Ok ||
                !reader.Get(receipt.Token) || receipt.Token == 0 || !reader.Get(receipt.Epoch) || receipt.Epoch == 0 ||
                !reader.Get(receipt.Result) || receipt.Result > static_cast<std::uint8_t>(Core::ActionResult::Interrupted))
                return false;
        }
        if (!reader.Rest.empty())
            return false;

        const auto active = static_cast<std::uint64_t>(std::count_if(handles.m_Slots.begin(), handles.m_Slots.end(),
            [](const auto& slot) { return slot.Type != HostType::Invalid; }));
        const auto limit = runtime.m_Policy.Limits.MaxEntities;
        if (limit && active > limit) return false;
        auto& entities = runtime.m_DeterministicSim->m_Entities;
        for (std::size_t i = 0; i < handles.m_Slots.size(); ++i)
        {
            const auto& slot = handles.m_Slots[i];
            if (slot.Type == HostType::Invalid)
                continue;
            const auto id = (std::uint64_t{slot.Generation} << 24) | i;
            runtime.m_EntityRngs.try_emplace(id, 0);
            entities.try_emplace(id);
        }
        runtime.m_Handles = std::move(handles);
        runtime.m_LastFrameHash = hash;
        runtime.m_FrameHashes[0] = {frame, hash};
        runtime.m_FrameHashNext = 1;
        runtime.m_FrameHashCount = 1;
        if (!RestoreCheckpoint(runtime, frame, state))
        {
            runtime.m_Handles = {};
            runtime.m_EntityRngs.clear();
            entities.clear();
            runtime.m_LastFrameHash = 0;
            runtime.m_FrameHashNext = 0;
            runtime.m_FrameHashCount = 0;
            return false;
        }
        runtime.Account(Resource::Entities, active, limit);
        runtime.m_FrameIndex = frame;
        runtime.m_HasFrame = true;
        runtime.m_ControlSequence = sequence;
        runtime.m_LogicalTime = time;
        for (const auto& receipt : receipts)
        {
            const Core::ActionDone payload{receipt.Token, receipt.Epoch, static_cast<Core::ActionResult>(receipt.Result)};
            inbound.AppendControl(Core::Id::ActionDone, receipt.Target,
                {reinterpret_cast<const std::uint8_t*>(&payload), Core::ActionDone::WireSize}, receipt.Producer);
        }
        return true;
    }
};

namespace
{
struct RestartBlocks { Bytes Script, Native, State; std::uint64_t PolicyHash = 0; };

bool ReadRestart(std::uint32_t frame, std::uint64_t hash, Bytes checkpoint, RestartBlocks& blocks)
{
    if (checkpoint.size() < sizeof(std::uint64_t))
        return false;
    const auto body = checkpoint.first(checkpoint.size() - sizeof(std::uint64_t));
    Reader reader(body);
    std::uint32_t index = 0;
    std::uint64_t expected = 0;
    return Fnv1a64({body.data(), body.size()}) == ReadUnaligned<std::uint64_t>(checkpoint.data() + body.size()) &&
        reader.Get(index) && index == frame && reader.Get(expected) && expected == hash &&
        reader.Block(blocks.Script) && reader.Block(blocks.Native) && reader.Block(blocks.State) &&
        (reader.Rest.empty() || reader.Get(blocks.PolicyHash)) && reader.Rest.empty();
}
}

std::vector<std::uint8_t> CaptureRestartCheckpoint(const Runtime& runtime, std::uint32_t frameIndex, Bytes scriptState)
{
    const auto native = ReplayCheckpointAccess::SaveNative(runtime);
    const auto state = CaptureCheckpoint(runtime, frameIndex);
    if (native.empty() || state.empty() || native.size() > detail::MaxReplayBlock ||
        state.size() > detail::MaxReplayBlock || scriptState.size() > detail::MaxReplayBlock)
        return {};
    Writer writer;
    writer.Put(frameIndex);
    writer.Put(runtime.GetLastFrameHash());
    writer.Block(scriptState);
    writer.Block(native);
    writer.Block(state);
    if (runtime.GetPolicyHash()) writer.Put(runtime.GetPolicyHash());
    writer.Put(Fnv1a64({writer.Bytes.data(), writer.Bytes.size()}));
    return std::move(writer.Bytes);
}

bool ReadRestartScriptState(std::uint32_t frameIndex, std::uint64_t frameHash, Bytes checkpoint, Bytes& scriptState, std::uint64_t policyHash)
{
    RestartBlocks blocks;
    if (!ReadRestart(frameIndex, frameHash, checkpoint, blocks) || blocks.PolicyHash != policyHash)
        return false;
    scriptState = blocks.Script;
    return true;
}

bool RestoreRestartCheckpoint(Runtime& runtime, std::uint32_t frameIndex, std::uint64_t frameHash, Bytes checkpoint)
{
    RestartBlocks blocks;
    return ReadRestart(frameIndex, frameHash, checkpoint, blocks) && blocks.PolicyHash == runtime.GetPolicyHash() &&
        ReplayCheckpointAccess::Restore(runtime, frameIndex, frameHash, blocks.Native, blocks.State);
}

bool ValidateReplayFrame(const ReplayFrame& frame, const SchemaRegistry& schema, std::string& error)
{
    if (!ValidateReplayInputs(frame.Inputs, schema, error))
        return false;
    std::vector<RawMessage> messages;
    if (!ReadWireFrame(frame.Inbound, BufferDir::Inbound, frame.FrameIndex, &schema, messages) ||
        !ReadWireFrame(frame.Outbound, BufferDir::Outbound, frame.FrameIndex, &schema, messages))
        return Fail(error, "Invalid wire frame at FrameIndex=" + std::to_string(frame.FrameIndex));
    const auto count = std::count_if(messages.begin(), messages.end(),
        [](const auto& message) { return !IsDebug(message.Header.MessageId); });
    auto hash = Fnv1a64U32LE(Fnv1a64U32LE(Fnv1a64Offset, frame.FrameIndex), static_cast<std::uint32_t>(count));
    for (const auto& message : messages)
        if (!IsDebug(message.Header.MessageId))
            hash = Fnv1a64({message.Wire.data(), message.Wire.size()}, hash);
    if (hash != frame.ExpectedFrameHash)
        return Fail(error, "Invalid ExpectedFrameHash at FrameIndex=" + std::to_string(frame.FrameIndex));
    error.clear();
    return true;
}

std::string DumpDesync(const ReplayFrame& expected, std::uint64_t actualHash,
    BufferSlice inbound, BufferSlice outbound, const Runtime& runtime)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "Desync Dump\nFrameIndex=" << expected.FrameIndex << std::hex << std::setfill('0')
        << "\nExpectedHash=0x" << std::setw(16) << expected.ExpectedFrameHash
        << "\nActualHash=0x" << std::setw(16) << actualHash << std::dec << '\n';
    const auto expectedIn = PrintMessages(out, "Expected Inbound", expected.Inbound, BufferDir::Inbound, expected.FrameIndex);
    const auto actualIn = PrintMessages(out, "Actual Inbound", {inbound.Data, inbound.Size}, BufferDir::Inbound, expected.FrameIndex);
    std::vector<RawMessage> expectedOrder, actualOrder;
    const auto expectedOut = PrintMessages(out, "Expected Outbound", expected.Outbound, BufferDir::Outbound,
        expected.FrameIndex, &expectedOrder);
    const auto actualOut = PrintMessages(out, "Actual Outbound", {outbound.Data, outbound.Size}, BufferDir::Outbound,
        expected.FrameIndex, &actualOrder);
    std::map<std::uint64_t, unsigned> differences;
    FindDifferences(expectedIn, actualIn, differences, 1);
    FindDifferences(expectedOut, actualOut, differences, 2);
    const auto [lhs, rhs] = std::ranges::mismatch(expectedOrder, actualOrder,
        [](const RawMessage& a, const RawMessage& b) { return std::ranges::equal(a.Wire, b.Wire); });
    if (lhs != expectedOrder.end() || rhs != actualOrder.end())
    {
        out << "First differing hashed Outbound message [" << (lhs - expectedOrder.begin()) << "]\n";
        const auto print = [&](const char* label, auto it, auto end) {
            out << "  " << label << ' ';
            if (it == end)
                out << "[missing]\n";
            else
                PrintMessage(out, *it);
        };
        print("Expected", lhs, expectedOrder.end());
        print("Actual", rhs, actualOrder.end());
    }
    for (std::size_t i = 0; i < (std::max)(expectedOrder.size(), actualOrder.size()); ++i)
        if (i >= expectedOrder.size() || i >= actualOrder.size() || !std::ranges::equal(expectedOrder[i].Wire, actualOrder[i].Wire))
        {
            if (i < expectedOrder.size()) differences[expectedOrder[i].Header.GetTarget().GetEntityId()] |= 2;
            if (i < actualOrder.size()) differences[actualOrder[i].Header.GetTarget().GetEntityId()] |= 2;
        }
    out << "Differing entities\n";
    for (const auto& [id, direction] : differences)
        out << "  EntityId=" << id << (direction & 1 ? " Inbound" : "") << (direction & 2 ? " Outbound" : "") << '\n';
    if (differences.empty())
        out << "  [frame metadata]\n";
    RngState state{};
    if (runtime.GetGlobalRngState(state))
    {
        out << "GlobalRngState=";
        PrintState(out, state);
    }
    for (const auto id : runtime.GetEntityRngIds())
        if (runtime.GetEntityRngState(id, state))
        {
            out << "EntityRngState EntityId=" << id << '=';
            PrintState(out, state);
        }
    return out.str();
}
}

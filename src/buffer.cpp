// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/buffer.hpp"

#include "lua.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <new>
#include <tuple>

namespace lf
{
namespace
{
namespace Core = gen::Core;
using HandoffPolicy = Core::MigrationHandoffPolicy;
constexpr std::size_t MinInboundBufferBytes = sizeof(FrameHeader) + sizeof(MessageHeader) + Core::EntitySpawned::WireSize;

template<class T>
constexpr std::size_t MaxArrayCount = (std::numeric_limits<std::ptrdiff_t>::max)() / sizeof(T);

template<class T>
std::unique_ptr<T[]> AllocateArray(std::size_t count, BufferAllocationPolicy allocation)
{
    static_assert(std::is_nothrow_default_constructible_v<T>);
    if (count == 0 || count > MaxArrayCount<T> ||
        (allocation.Allow && !allocation.Allow(allocation.Context, count * sizeof(T))))
        return {};
    return std::unique_ptr<T[]>(new (std::nothrow) T[count]);
}

template<class T>
bool ReserveArray(std::unique_ptr<T[]>& storage, std::size_t& capacity, std::size_t used,
    std::size_t required, BufferAllocationPolicy allocation)
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (required <= capacity)
        return true;

    const auto doubled = capacity + (std::min)(capacity, MaxArrayCount<T> - capacity);
    const auto nextCapacity = (std::max)(required, doubled);
    auto next = AllocateArray<T>(nextCapacity, allocation);
    if (!next)
        return false;
    if (used != 0)
        std::memcpy(next.get(), storage.get(), used * sizeof(T));
    storage = std::move(next);
    capacity = nextCapacity;
    return true;
}

int RunLuauOperation(lua_State* state)
{
    const auto* operation = static_cast<LuauProtectedOperation*>(lua_touserdata(state, 1));
    operation->Run(state, operation->Context);
    return 0;
}

int RegisterTrampoline(lua_State* state)
{
    auto* reference = static_cast<int*>(lua_touserdata(state, 1));
    lua_pushcfunction(state, RunLuauOperation, "LuauFlowProtectedCall");
    *reference = lua_ref(state, -1);
    lua_pop(state, 1);
    return 0;
}

struct LuauAllocation
{
    std::size_t Capacity;
    BufferSlice Prefix;
    std::uint8_t* Data = nullptr;
    int Reference = LUA_NOREF;
};

void AllocateLuauBuffer(lua_State* state, void* context)
{
    auto& allocation = *static_cast<LuauAllocation*>(context);
    auto* data = static_cast<std::uint8_t*>(lua_newbuffer(state, allocation.Capacity));
    if (allocation.Prefix.Size != 0)
        std::memcpy(data, allocation.Prefix.Data, allocation.Prefix.Size);
    allocation.Reference = lua_ref(state, -1);
    lua_pop(state, 1);
    allocation.Data = data;
}

bool ProtectedAllocate(lua_State* state, int trampoline, LuauAllocation& allocation)
{
    if (!lua_checkstack(state, 2))
        return false;
    const int top = lua_gettop(state);
    LuauProtectedOperation operation{AllocateLuauBuffer, &allocation};
    lua_getref(state, trampoline);
    lua_pushlightuserdata(state, &operation);
    const int status = lua_pcall(state, 1, 0, 0);
    lua_settop(state, top);
    return status == LUA_OK && allocation.Reference > LUA_REFNIL;
}

constexpr MessageHeader MakeMessageHeader(std::uint16_t id, Handle target, std::uint16_t payloadSize)
{
    return {id, payloadSize, static_cast<std::uint32_t>(target.Raw), static_cast<std::uint32_t>(target.Raw >> 32)};
}

constexpr bool IsControl(std::uint16_t id)
{
    return id == Core::Id::EntitySpawned || id == Core::Id::HostMigrated ||
        id == Core::Id::ActionDone || id == Core::Id::EntityDespawned;
}

constexpr bool IsDebug(std::uint16_t id)
{
    return id >= 0x00F0 && id <= 0x00FF;
}

constexpr unsigned PhaseOrder(std::uint16_t id)
{
    switch (id)
    {
    case Core::Id::EntitySpawned: return 0;
    case Core::Id::HostMigrated: return 1;
    case Core::Id::EntityDespawned: return 3;
    default: return 2;
    }
}

constexpr HandoffPolicy MergePolicy(HandoffPolicy earlier, HandoffPolicy later)
{
    if (earlier == HandoffPolicy::Cancel || later == HandoffPolicy::Cancel)
        return HandoffPolicy::Cancel;
    if (earlier == HandoffPolicy::Reemit || later == HandoffPolicy::Reemit)
        return HandoffPolicy::Reemit;
    return HandoffPolicy::ContinueExisting;
}

template<class T>
BufferSlice AsBytes(const T& value)
{
    return {reinterpret_cast<const std::uint8_t*>(&value), sizeof(T)};
}

// Keep common scalar payloads inline, including unaligned sources and destinations.
void CopyPayload(std::uint8_t* dst, const std::uint8_t* src, std::size_t size)
{
    switch (size)
    {
    case 0: return;
    case 4: std::memcpy(dst, src, 4); return;
    case 8: std::memcpy(dst, src, 8); return;
    case 12: std::memcpy(dst, src, 12); return;
    case 16: std::memcpy(dst, src, 16); return;
    default: std::memcpy(dst, src, size); return;
    }
}

void WriteMessage(std::uint8_t*& cursor, MessageHeader header, const std::uint8_t* payload)
{
    std::memcpy(cursor, &header, sizeof(header));
    cursor += sizeof(header);
    if (header.PayloadSize != 0)
    {
        CopyPayload(cursor, payload, header.PayloadSize);
        cursor += header.PayloadSize;
    }
}

bool ReadMessage(BufferSlice bytes, std::size_t& offset, MessageView& message)
{
    if (offset > bytes.Size || bytes.Size - offset < sizeof(MessageHeader))
        return false;

    MessageHeader header;
    std::memcpy(&header, bytes.Data + offset, sizeof(header));
    const std::size_t payloadOffset = offset + sizeof(header);
    if (bytes.Size - payloadOffset < header.PayloadSize)
        return false;

    message = {header.MessageId, header.PayloadSize, header.GetTarget(), bytes.Data + payloadOffset};
    offset = payloadOffset + header.PayloadSize;
    return true;
}
}

int CreateLuauProtectedTrampoline(lua_State* state)
{
    if (!state)
        return LUA_NOREF;
    const int top = lua_gettop(state);
    int reference = LUA_NOREF;
    const int status = lua_cpcall(state, RegisterTrampoline, &reference);
    lua_settop(state, top);
    return status == LUA_OK ? reference : LUA_NOREF;
}

RawBuffer::RawBuffer(std::uint32_t initialBytes, std::uint32_t maxBytes)
    : m_MaxBytes(maxBytes)
{
    Reserve((std::min)(initialBytes, maxBytes));
}

RawBuffer::~RawBuffer()
{
    ReleaseLuauBuffer();
}

BufferStatus RawBuffer::BindLuauBuffer(lua_State* state, int protectedTrampolineRef)
{
    if (!state || protectedTrampolineRef <= LUA_REFNIL || m_State)
        return BufferStatus::InvalidArgument;

    LuauAllocation allocation{m_Capacity, Slice()};
    if (!ProtectedAllocate(state, protectedTrampolineRef, allocation))
        return BufferStatus::OutOfMemory;

    m_State = lua_mainthread(state);
    m_ProtectedTrampolineRef = protectedTrampolineRef;
    m_BufferRef = allocation.Reference;
    m_Data = allocation.Data;
    m_Owned.reset();
    return BufferStatus::Ok;
}

void RawBuffer::ReleaseLuauBuffer()
{
    if (!m_State)
        return;
    m_BufferRef = lua_unref(m_State, m_BufferRef);
    m_ProtectedTrampolineRef = LUA_NOREF;
    m_State = nullptr;
    m_Data = nullptr;
    m_Size = 0;
    m_Capacity = 0;
}

bool RawBuffer::PushLuauBuffer(lua_State* state) const
{
    if (!state || !m_State || lua_mainthread(state) != m_State || !lua_checkstack(state, 1))
        return false;
    lua_getref(state, m_BufferRef);
    return true;
}

std::size_t RawBuffer::GrowthCapacity(std::size_t requiredBytes) const
{
    const auto doubled = m_Capacity + (std::min)(m_Capacity, m_MaxBytes - m_Capacity);
    return (std::max)(doubled, requiredBytes);
}

BufferStatus RawBuffer::Reserve(std::size_t requiredBytes)
{
    if (requiredBytes > m_MaxBytes)
        return BufferStatus::Overflow;
    if (requiredBytes <= m_Capacity)
        return BufferStatus::Ok;
    if (m_State)
        return GrowWithLuau(m_State, m_Size, requiredBytes);

    const auto capacity = GrowthCapacity(requiredBytes);
    std::unique_ptr<std::uint8_t[]> data(new (std::nothrow) std::uint8_t[capacity]);
    if (!data)
        return BufferStatus::OutOfMemory;
    if (m_Size != 0)
        std::memcpy(data.get(), m_Data, m_Size);
    m_Owned = std::move(data);
    m_Data = m_Owned.get();
    m_Capacity = capacity;
    return BufferStatus::Ok;
}

BufferStatus RawBuffer::GrowWithLuau(lua_State* state, std::size_t currentCursor,
    std::size_t requiredBytes, bool pushBuffer)
{
    if (!state || !m_State || lua_mainthread(state) != m_State || currentCursor > m_Capacity ||
        requiredBytes < currentCursor)
        return BufferStatus::InvalidArgument;
    if (requiredBytes > m_MaxBytes)
        return BufferStatus::Overflow;
    if (requiredBytes <= m_Capacity)
    {
        if (pushBuffer && !PushLuauBuffer(state))
            return BufferStatus::OutOfMemory;
        m_Size = currentCursor;
        return BufferStatus::Ok;
    }

    LuauAllocation allocation{GrowthCapacity(requiredBytes), {m_Data, currentCursor}};
    if (!ProtectedAllocate(state, m_ProtectedTrampolineRef, allocation))
        return BufferStatus::OutOfMemory;

    // ProtectedAllocate reserved two stack slots in the caller before running the trampoline.
    if (pushBuffer)
        lua_getref(state, allocation.Reference);
    const int oldRef = m_BufferRef;
    m_Data = allocation.Data;
    m_Capacity = allocation.Capacity;
    m_Size = currentCursor;
    m_BufferRef = allocation.Reference;
    lua_unref(state, oldRef);
    return BufferStatus::Ok;
}

bool RawBuffer::SetSize(std::size_t size)
{
    if (size > m_Capacity)
        return false;
    m_Size = size;
    return true;
}

void RawBuffer::Reset()
{
#ifndef NDEBUG
    if (m_Capacity != 0)
        std::memset(m_Data, 0xDD, m_Capacity);
#endif
    m_Size = 0;
}

InboundBuffer::InboundBuffer(const SchemaRegistry& schema, HandleRegistry& handles, std::uint64_t runtimeId,
    std::uint32_t maxBufferBytes, std::size_t controlCapacity, bool bDeterministicExecution,
    std::uint32_t initialBufferBytes, BufferAllocationPolicy allocation)
    : m_Schema(schema), m_Handles(handles), m_RuntimeId(runtimeId), m_Deterministic(bDeterministicExecution),
      m_Front(initialBufferBytes, maxBufferBytes), m_Allocation(allocation),
      m_PendingControlQueue(AllocateArray<PendingControl>(controlCapacity, allocation)),
      m_ControlCapacity(controlCapacity)
{
}

InboundBuffer::~InboundBuffer() = default;

BufferStatus InboundBuffer::ValidateInput(std::size_t payloadSize, ProducerKey producer) const
{
    const auto capacity = m_Front.MaxBufferBytes();
    if (capacity < MinInboundBufferBytes)
        return BufferStatus::InvalidCapacity;
    if (payloadSize > (std::numeric_limits<std::uint16_t>::max)() ||
        payloadSize > capacity - sizeof(FrameHeader) - sizeof(MessageHeader))
        return BufferStatus::Overflow;
    if (m_Deterministic)
    {
        constexpr auto simDomain = static_cast<std::uint8_t>(ProducerDomain::DeterministicSimEntity);
        const auto domain = producer.ProducerId >> 56;
        const auto source = producer.ProducerId & 0x00FFFFFFFFFFFFFFull;
        if (producer.LocalSeq == 0 || domain > simDomain || (domain == simDomain && source > Handle::EntityIdMask))
            return BufferStatus::InvalidProducerKey;
    }
    return BufferStatus::Ok;
}

BufferStatus InboundBuffer::WriteRaw(std::uint16_t messageId, Handle target, BufferSlice payload,
    ProducerKey producer)
{
    if (IsControl(messageId))
        return BufferStatus::ForbiddenMessage;
    if (const auto status = ValidateInput(payload.Size, producer); status != BufferStatus::Ok)
        return status;
    if (payload.Size != 0 && !payload.Data)
        return BufferStatus::InvalidArgument;
    const auto* meta = m_Schema.FindMessageMeta(messageId);
    if (!meta || meta->Dir != BufferDir::Inbound || !meta->AcceptsPayload(payload.Data, payload.Size))
        return BufferStatus::InvalidSchema;
    const auto nextPayloadSize = m_PayloadSize + payload.Size;
    if (!ReserveArray(m_NextEvents, m_EventCapacity, m_EventEnd, m_EventEnd + 1, m_Allocation) ||
        !ReserveArray(m_NextPayload, m_PayloadCapacity, m_PayloadSize, nextPayloadSize, m_Allocation))
        return BufferStatus::OutOfMemory;

    if (payload.Size != 0)
        CopyPayload(m_NextPayload.get() + m_PayloadSize, payload.Data, payload.Size);
    m_NextEvents[m_EventEnd++] = {
        MakeMessageHeader(messageId, target, static_cast<std::uint16_t>(payload.Size)), producer, m_PayloadSize};
    m_PayloadSize = nextPayloadSize;
    return BufferStatus::Ok;
}

InboundBuffer::PendingControl& InboundBuffer::ControlAt(std::size_t offset)
{
    return m_PendingControlQueue[(m_ControlHead + offset) % m_ControlCapacity];
}

BufferStatus InboundBuffer::QueueControl(std::uint16_t id, Handle target, BufferSlice payload,
    ProducerKey producer)
{
    if (const auto status = ValidateInput(payload.Size, producer); status != BufferStatus::Ok)
        return status;
    if (m_ControlCount == m_ControlCapacity)
        return BufferStatus::Overflow;
    if (!m_PendingControlQueue)
        return BufferStatus::OutOfMemory;

    AppendControl(id, target, payload, producer);
    return BufferStatus::Ok;
}

void InboundBuffer::AppendControl(std::uint16_t id, Handle target, BufferSlice payload, ProducerKey producer)
{
    auto& entry = ControlAt(m_ControlCount++);
    entry.Header = MakeMessageHeader(id, target, static_cast<std::uint16_t>(payload.Size));
    entry.Producer = producer;
    std::memcpy(entry.Payload, payload.Data, payload.Size);
}

BufferStatus InboundBuffer::QueueSpawn(Handle target, Core::EntitySpawned payload, ProducerKey producer)
{
    return QueueControl(Core::Id::EntitySpawned, target, AsBytes(payload), producer);
}

BufferStatus InboundBuffer::QueueDespawn(Handle target, Core::EntityDespawned payload, ProducerKey producer)
{
    return QueueControl(Core::Id::EntityDespawned, target, AsBytes(payload), producer);
}

BufferStatus InboundBuffer::SubmitActionDone(ActionTicket ticket, Core::ActionResult result, ProducerKey producer)
{
    auto* slot = m_Handles.FindInFlight(ticket.Handle);
    if (ticket.RuntimeId != m_RuntimeId || ticket.Token == 0 || !slot || slot->bCompleted ||
        slot->ActiveToken != ticket.Token || slot->ActiveHandle != ticket.Handle ||
        slot->ActiveEpoch != ticket.StartEpoch ||
        m_Handles.ResolveById(ticket.Handle.GetEntityId()).HostEpoch != ticket.StartEpoch)
        return BufferStatus::InvalidTicket;

    // Cancellation may finish asynchronously (including worker staging). Accept
    // one stop acknowledgement for the exact revoked slot, without queueing a
    // terminal result for a script that has already abandoned its wait.
    if (slot->bCancelledByScript)
    {
        if (result != Core::ActionResult::Cancelled || !slot->bHostCancelDelivered)
            return BufferStatus::InvalidTicket;
        slot->bCompleted = true;
        return BufferStatus::Ok;
    }
    const Core::ActionDone payload{ticket.Token, ticket.StartEpoch, result};
    const auto status = QueueControl(Core::Id::ActionDone, ticket.Handle, AsBytes(payload), producer);
    if (status == BufferStatus::Ok)
        slot->bCompleted = true;
    return status;
}

InboundBuffer::PendingControl* InboundBuffer::FindMigration(Handle target)
{
    if (target.GetSlot() >= m_MigrationCapacity)
        return nullptr;
    const auto index = m_MigrationIndices[target.GetSlot()];
    if (index == 0)
        return nullptr;
    auto& entry = m_PendingControlQueue[index - 1];
    return entry.Header.GetTarget().GetEntityId() == target.GetEntityId() ? &entry : nullptr;
}

BufferStatus InboundBuffer::Rebind(Handle current, HostType newType, std::uint64_t newHostUserData,
    HandoffPolicy policy, MigrationResult& result, ProducerKey producer)
{
    result = {};
    if (const auto status = ValidateInput(Core::HostMigrated::WireSize, producer); status != BufferStatus::Ok)
        return status;
    if (!m_Handles.IsValidExact(current) || newType == HostType::Invalid || (policy != HandoffPolicy::Cancel &&
            policy != HandoffPolicy::ContinueExisting && policy != HandoffPolicy::Reemit))
        return BufferStatus::InvalidArgument;

    auto* pending = FindMigration(current);
    if (!pending)
    {
        if (m_ControlCount == m_ControlCapacity)
            return BufferStatus::Overflow;
        if (!m_PendingControlQueue)
            return BufferStatus::OutOfMemory;
        const auto required = std::size_t{current.GetSlot()} + 1;
        if (required > m_MigrationCapacity)
        {
            const auto previousCapacity = m_MigrationCapacity;
            if (!ReserveArray(m_MigrationIndices, m_MigrationCapacity, previousCapacity, required, m_Allocation))
                return BufferStatus::OutOfMemory;
            std::fill_n(m_MigrationIndices.get() + previousCapacity, m_MigrationCapacity - previousCapacity, 0);
        }
    }

    const auto previous = m_Handles.ResolveById(current.GetEntityId());
    alignas(std::max_align_t) Core::HostMigrated payload{};
    if (pending)
    {
        std::memcpy(&payload, pending->Payload, sizeof(payload));
        policy = MergePolicy(payload.HandoffPolicy, policy);
    }
    else
    {
        payload.PrevHost = static_cast<std::uint8_t>(current.GetHostType());
        payload.PrevEpoch = previous.HostEpoch;
    }

    std::uint16_t newEpoch = 0;
    const Handle newHandle = m_Handles.Rebind(current, newType, newHostUserData, newEpoch);
    auto* slot = m_Handles.FindInFlight(newHandle);
    auto token = slot->bTerminalDeliveredToLuau || slot->bCancelledByScript ? 0 : slot->ActiveToken;
    if (token != 0 && slot->bCompleted)
        policy = HandoffPolicy::ContinueExisting;
    else if (token != 0 && policy == HandoffPolicy::ContinueExisting &&
        (slot->ActiveHandle != current || slot->ActiveEpoch != previous.HostEpoch))
    {
        // A residual token without a matching owner cannot authorize a replacement
        // ticket. A pending Cancel or Reemit already took precedence in MergePolicy.
        *slot = {};
        token = 0;
    }
    payload.NewHost = static_cast<std::uint8_t>(newType);
    payload.NewEpoch = newEpoch;
    payload.ActiveToken = token;
    payload.HandoffPolicy = policy;

    if (pending)
    {
        pending->Header = MakeMessageHeader(Core::Id::HostMigrated, newHandle, Core::HostMigrated::WireSize);
        std::memcpy(pending->Payload, &payload, sizeof(payload));
    }
    else
    {
        m_MigrationIndices[current.GetSlot()] =
            (m_ControlHead + m_ControlCount) % m_ControlCapacity + 1;
        AppendControl(Core::Id::HostMigrated, newHandle, AsBytes(payload), producer);
    }

    result = {newHandle, newEpoch, policy, {}};
    if (token != 0 && !slot->bCompleted)
    {
        if (policy == HandoffPolicy::ContinueExisting)
        {
            slot->ActiveHandle = newHandle;
            slot->ActiveEpoch = newEpoch;
            slot->LastDispatchedEpoch = newEpoch;
            result.ReplacementTicket = {m_RuntimeId, newHandle, token, newEpoch, 0};
        }
        else
        {
            slot->ActiveHandle = {};
            slot->ActiveEpoch = 0;
            slot->LastDispatchedEpoch = 0;
        }
    }
    return BufferStatus::Ok;
}

bool InboundBuffer::AlignPendingMigration(Handle target)
{
    const auto* slot = m_Handles.FindInFlight(target);
    auto* pending = FindMigration(target);
    if (!pending || !slot || slot->ActiveToken == 0 || slot->bCompleted ||
        slot->ActiveHandle != target ||
        slot->ActiveEpoch != m_Handles.ResolveById(target.GetEntityId()).HostEpoch)
        return false;

    alignas(std::max_align_t) Core::HostMigrated payload;
    std::memcpy(&payload, pending->Payload, sizeof(payload));
    payload.ActiveToken = slot->ActiveToken;
    payload.HandoffPolicy = HandoffPolicy::ContinueExisting;
    std::memcpy(pending->Payload, &payload, sizeof(payload));
    return true;
}

MessageView InboundBuffer::ViewEvent(const PendingEvent& event) const
{
    return {event.Header.MessageId, event.Header.PayloadSize, event.Header.GetTarget(),
        event.Header.PayloadSize == 0 ? nullptr : m_NextPayload.get() + event.Offset};
}

void InboundBuffer::DeliverControl(const PendingControl& control)
{
    const auto target = control.Header.GetTarget();
    if (control.Header.MessageId == Core::Id::ActionDone)
    {
        alignas(std::max_align_t) Core::ActionDone receipt;
        std::memcpy(&receipt, control.Payload, sizeof(receipt));
        const auto current = m_Handles.ResolveById(target.GetEntityId()).Handle;
        auto* slot = m_Handles.FindInFlight(current);
        if (slot && slot->ActiveToken == receipt.Token)
            slot->bTerminalDeliveredToLuau = true;
    }
    else if (control.Header.MessageId == Core::Id::HostMigrated)
    {
        auto& index = m_MigrationIndices[target.GetSlot()];
        if (index != 0 && &m_PendingControlQueue[index - 1] == &control)
        {
            index = 0;
            // Cancel and Reemit need the old token only until this migration reaches
            // the front buffer. A successful Luau reemit registers it again at the
            // new epoch. Never retire a newer action or an accepted terminal result.
            alignas(std::max_align_t) Core::HostMigrated migration;
            std::memcpy(&migration, control.Payload, sizeof(migration));
            if (migration.ActiveToken != 0 && migration.HandoffPolicy != HandoffPolicy::ContinueExisting)
            {
                auto* slot = m_Handles.FindInFlight(target);
                if (slot && slot->ActiveToken == migration.ActiveToken && slot->ActiveHandle.IsZero() && !slot->bCompleted)
                    *slot = {};
            }
        }
    }
}

void InboundBuffer::Consume(std::size_t controls, std::size_t events)
{
    for (std::size_t i = 0; i < controls; ++i)
        DeliverControl(ControlAt(i));
    if (controls != 0)
        m_ControlHead = (m_ControlHead + controls) % m_ControlCapacity;
    m_ControlCount -= controls;

    if (events == 0)
        return;
    m_EventHead += events;
    const auto remainingEvents = m_EventEnd - m_EventHead;
    if (remainingEvents == 0)
    {
        m_EventHead = 0;
        m_EventEnd = 0;
        m_PayloadSize = 0;
        return;
    }

    const auto consumedBytes = m_NextEvents[m_EventHead].Offset;
    const auto remainingBytes = m_PayloadSize - consumedBytes;
    // Compact only once the reclaimed prefix can pay for moving the live records and payload.
    if (m_EventHead * sizeof(PendingEvent) + consumedBytes < remainingEvents * sizeof(PendingEvent) + remainingBytes)
        return;
    std::memmove(m_NextEvents.get(), m_NextEvents.get() + m_EventHead, remainingEvents * sizeof(PendingEvent));
    if (consumedBytes != 0 && remainingBytes != 0)
        std::memmove(m_NextPayload.get(), m_NextPayload.get() + consumedBytes, remainingBytes);
    for (std::size_t i = 0; i < remainingEvents; ++i)
        m_NextEvents[i].Offset -= consumedBytes;
    m_EventHead = 0;
    m_EventEnd = remainingEvents;
    m_PayloadSize = remainingBytes;
}

BufferStatus InboundBuffer::FlushToFront(std::uint32_t frameIndex)
{
    if (m_Front.Size() != 0)
        return BufferStatus::Busy;
    if (!m_Schema.IsFinalized())
        return BufferStatus::InvalidSchema;
    if (m_Front.MaxBufferBytes() < MinInboundBufferBytes)
        return BufferStatus::InvalidCapacity;
    return m_Deterministic ? SortByEntity(frameIndex) : FlushFifo(frameIndex);
}

BufferStatus InboundBuffer::FlushFifo(std::uint32_t frameIndex)
{
    const auto limit = m_Front.MaxBufferBytes();
    std::size_t size = sizeof(FrameHeader);
    std::size_t controls = 0;
    std::size_t events = 0;
    for (; controls < m_ControlCount; ++controls)
    {
        const auto wireSize = sizeof(MessageHeader) + ControlAt(controls).Header.PayloadSize;
        if (wireSize > limit - size)
            break;
        size += wireSize;
    }
    if (controls == m_ControlCount && m_EventHead != m_EventEnd)
    {
        // The arena stores event payloads without gaps. The first live offset
        // excludes a consumed prefix even when compaction was deferred.
        const auto pending = m_EventEnd - m_EventHead;
        const auto payloadBytes = m_PayloadSize - m_NextEvents[m_EventHead].Offset;
        if (pending <= (limit - size) / sizeof(MessageHeader) &&
            payloadBytes <= limit - size - pending * sizeof(MessageHeader))
        {
            size += pending * sizeof(MessageHeader) + payloadBytes;
            events = pending;
        }
        else
        {
            for (; events < pending; ++events)
            {
                const auto wireSize = sizeof(MessageHeader) + m_NextEvents[m_EventHead + events].Header.PayloadSize;
                if (wireSize > limit - size)
                    break;
                size += wireSize;
            }
        }
    }

    if (const auto status = m_Front.Reserve(size); status != BufferStatus::Ok)
        return status;
    auto* cursor = m_Front.Data() + sizeof(FrameHeader);
    bool hasDebug = false;
    for (std::size_t i = 0; i < controls; ++i)
    {
        const auto& control = ControlAt(i);
        WriteMessage(cursor, control.Header, control.Payload);
    }
    for (std::size_t i = 0; i < events; ++i)
    {
        const auto& event = m_NextEvents[m_EventHead + i];
        WriteMessage(cursor, event.Header, ViewEvent(event).Payload);
        hasDebug |= IsDebug(event.Header.MessageId);
    }
    FinalizeFront(frameIndex, size, controls + events, hasDebug);
    Consume(controls, events);
    return BufferStatus::Ok;
}

BufferStatus InboundBuffer::SortByEntity(std::uint32_t frameIndex)
{
    const auto limit = m_Front.MaxBufferBytes();
    std::size_t size = sizeof(FrameHeader);
    const auto account = [&size, limit](std::uint16_t payloadSize) {
        const auto wireSize = sizeof(MessageHeader) + payloadSize;
        if (wireSize > limit - size)
            return false;
        size += wireSize;
        return true;
    };
    for (std::size_t i = 0; i < m_ControlCount; ++i)
        if (!account(ControlAt(i).Header.PayloadSize))
            return BufferStatus::Overflow;
    for (std::size_t i = m_EventHead; i < m_EventEnd; ++i)
        if (!account(m_NextEvents[i].Header.PayloadSize))
            return BufferStatus::Overflow;

    const auto eventCount = m_EventEnd - m_EventHead;
    const auto entryCount = m_ControlCount + eventCount;
    if (!ReserveArray(m_SortEntries, m_SortCapacity, 0, entryCount, m_Allocation))
        return BufferStatus::OutOfMemory;

    for (std::size_t i = 0; i < m_ControlCount; ++i)
    {
        const auto& control = ControlAt(i);
        const auto header = control.Header;
        m_SortEntries[i] = {{header.MessageId, header.PayloadSize, header.GetTarget(), control.Payload},
            control.Producer, i};
    }
    for (std::size_t i = 0; i < eventCount; ++i)
    {
        const auto& event = m_NextEvents[m_EventHead + i];
        const auto index = m_ControlCount + i;
        m_SortEntries[index] = {ViewEvent(event), event.Producer, index};
    }

    if (entryCount > 1)
    {
        const auto key = [](const SortEntry& entry) {
            return std::tuple{PhaseOrder(entry.View.MessageId), entry.View.Target.GetEntityId(), entry.View.MessageId,
                entry.Producer.ProducerId, entry.Producer.LocalSeq};
        };
        auto* begin = m_SortEntries.get();
        auto* end = begin + entryCount;
        // Preserve insertion order for equal keys without allocating stable-sort scratch each frame.
        std::sort(begin, end, [&key](const SortEntry& lhs, const SortEntry& rhs) {
            const auto lhsKey = key(lhs);
            const auto rhsKey = key(rhs);
            return lhsKey == rhsKey ? lhs.Index < rhs.Index : lhsKey < rhsKey;
        });
        const auto duplicate = std::adjacent_find(begin, end,
            [&key](const SortEntry& lhs, const SortEntry& rhs) { return key(lhs) == key(rhs); });
        if (duplicate != end)
            return BufferStatus::InvalidProducerKey;
    }

    if (const auto status = m_Front.Reserve(size); status != BufferStatus::Ok)
        return status;
    auto* cursor = m_Front.Data() + sizeof(FrameHeader);
    bool hasDebug = false;
    for (std::size_t i = 0; i < entryCount; ++i)
    {
        const auto& view = m_SortEntries[i].View;
        WriteMessage(cursor, MakeMessageHeader(view.MessageId, view.Target, view.PayloadSize), view.Payload);
        hasDebug |= IsDebug(view.MessageId);
    }
    FinalizeFront(frameIndex, size, entryCount, hasDebug);
    Consume(m_ControlCount, eventCount);
    return BufferStatus::Ok;
}

void InboundBuffer::FinalizeFront(std::uint32_t frameIndex, std::size_t size, std::size_t count, bool bHasDebug)
{
    FrameHeader header;
    if (m_Deterministic)
        header.Flags |= FrameHeader::SortedFlag;
    if (bHasDebug)
        header.Flags |= FrameHeader::DebugFlag;
    const auto hash = m_Schema.GetCombinedHash();
    header.SchemaHashLo = static_cast<std::uint32_t>(hash);
    header.SchemaHashHi = static_cast<std::uint32_t>(hash >> 32);
    header.FrameIndex = frameIndex;
    header.MessageCount = static_cast<std::uint32_t>(count);
    header.PayloadBytes = static_cast<std::uint32_t>(size - sizeof(header));
    std::memcpy(m_Front.Data(), &header, sizeof(header));
    m_Front.SetSize(size);
}

void InboundBuffer::EndFrame()
{
    m_Front.Reset();
}

OutboundBuffer::OutboundBuffer(std::uint32_t initialBytes, std::uint32_t maxBytes)
    : m_Storage(initialBytes, maxBytes)
{
}

BufferStatus OutboundBuffer::Validate(std::size_t bytesWritten, std::uint32_t yieldedMsgCount,
    const SchemaRegistry& schema)
{
    m_ValidatedBytes = 0;
    m_Storage.SetSize(0);
    if (!schema.IsFinalized())
        return BufferStatus::InvalidSchema;
    if (bytesWritten < sizeof(FrameHeader) || bytesWritten > m_Storage.Capacity())
        return BufferStatus::InvalidFrame;

    FrameHeader header;
    std::memcpy(&header, m_Storage.Data(), sizeof(header));
    if (header.Magic != FrameHeader::ExpectedMagic || header.WireVersion != FrameHeader::ExpectedWireVersion ||
        (header.Flags & FrameHeader::DirectionFlag) != static_cast<std::uint16_t>(BufferDir::Outbound) ||
        header.Reserved != 0 || header.PayloadBytes != bytesWritten - sizeof(header) ||
        header.MessageCount != yieldedMsgCount)
        return BufferStatus::InvalidFrame;

    const auto hash = schema.GetCombinedHash();
    if (header.SchemaHashLo != static_cast<std::uint32_t>(hash) ||
        header.SchemaHashHi != static_cast<std::uint32_t>(hash >> 32))
        return BufferStatus::SchemaHashMismatch;

    const BufferSlice bytes{m_Storage.Data(), bytesWritten};
    std::size_t cursor = sizeof(header);
    const MessageMeta* meta = nullptr;
    for (std::uint32_t i = 0; i < header.MessageCount; ++i)
    {
        MessageView message;
        if (!ReadMessage(bytes, cursor, message))
            return BufferStatus::InvalidFrame;
        if (!meta || meta->MessageId != message.MessageId)
            meta = schema.FindMessageMeta(message.MessageId);
        if (!meta || meta->Dir != BufferDir::Outbound || !meta->AcceptsPayload(message.Payload, message.PayloadSize))
            return BufferStatus::InvalidFrame;
    }
    if (cursor != bytesWritten)
        return BufferStatus::InvalidFrame;

    m_ValidatedBytes = bytesWritten;
    m_Storage.SetSize(bytesWritten);
    return BufferStatus::Ok;
}

bool OutboundBuffer::ReadNext(std::size_t& offset, MessageView& message) const
{
    return offset >= sizeof(FrameHeader) && ReadMessage(View(), offset, message);
}

std::optional<std::uint64_t> OutboundBuffer::ComputeHash() const
{
    const auto bytes = View();
    if (bytes.Size < sizeof(FrameHeader))
        return std::nullopt;

    FrameHeader header;
    std::memcpy(&header, bytes.Data, sizeof(header));
    std::uint32_t filteredCount = 0;
    MessageView message;
    std::size_t offset = sizeof(header);
    while (ReadNext(offset, message))
        if (!IsDebug(message.MessageId))
            ++filteredCount;

    auto hash = Fnv1a64U32LE(Fnv1a64U32LE(Fnv1a64Offset, header.FrameIndex), filteredCount);
    offset = sizeof(header);
    while (offset < bytes.Size)
    {
        const auto start = offset;
        if (!ReadNext(offset, message))
            return std::nullopt;
        if (!IsDebug(message.MessageId))
            hash = Fnv1a64({bytes.Data + start, offset - start}, hash);
    }
    return hash;
}

void OutboundBuffer::Reset()
{
    m_ValidatedBytes = 0;
    m_Storage.Reset();
}

struct InboundStaging::Shard
{
    struct Record
    {
        MessageHeader Header;
        ReceiptCandidate Candidate{};
        std::unique_ptr<std::uint8_t[]> Payload;
        std::size_t PayloadCapacity = 0;
        bool bReceipt = false;
    };

    std::unique_ptr<Record[]> Records;
    std::size_t Capacity = 0;
    std::atomic<std::size_t> Read{0};
    std::atomic<std::size_t> Write{0};
    std::atomic<std::uint64_t> PayloadBytes{0};
    std::size_t DrainEnd = 0; // Owner-only snapshot of the producer boundary.

    std::size_t Advance(std::size_t cursor) const { return (cursor + 1) % Capacity; }

    Record* Prepare(std::size_t& next)
    {
        const auto cursor = Write.load(std::memory_order_relaxed);
        next = Advance(cursor);
        if (next == Read.load(std::memory_order_acquire))
            return nullptr;
        return &Records[cursor];
    }
};

static_assert(std::atomic<std::size_t>::is_always_lock_free);

bool RuntimeQueueConfig::IsValid() const
{
    // Use the same portable signed byte range for host queue storage on all targets.
    // Check by division before adding the extra ring slot or multiplying capacities.
    constexpr std::uint64_t budget = INT32_MAX;
    constexpr auto control = sizeof(InboundBuffer::PendingControl);
    constexpr auto record = sizeof(InboundStaging::Shard::Record);
    if (!ControlCapacity || ControlCapacity > budget / control) return false;
    if (!EnableWorkerStaging) return true;
    if (!StagingShardCount || !StagingRecordsPerShard) return false;
    const auto perShard = (budget - ControlCapacity * control) / StagingShardCount;
    return perShard > sizeof(InboundStaging::Shard) &&
        StagingRecordsPerShard < (perShard - sizeof(InboundStaging::Shard)) / record;
}

void InboundStaging::MemoryUsage(std::uint64_t& shards, std::uint64_t& records, std::uint64_t& payloads) const
{
    if (!m_Shards) return;
    shards = m_ShardCount * sizeof(Shard);
    for (std::size_t i = 0; i < m_ShardCount; ++i)
    {
        records += m_Shards[i].Capacity * sizeof(Shard::Record);
        payloads += m_Shards[i].PayloadBytes.load(std::memory_order_relaxed);
    }
}

InboundStaging::InboundStaging(std::size_t shardCount, std::size_t recordsPerShard,
    BufferAllocationPolicy allocation, const SchemaRegistry* schema)
    : m_Allocation(allocation), m_ShardCount(shardCount), m_Schema(schema)
{
    if (recordsPerShard >= MaxArrayCount<Shard::Record>)
        return;
    auto shards = AllocateArray<Shard>(shardCount, allocation);
    if (!shards)
        return;
    for (std::size_t i = 0; i < shardCount; ++i)
    {
        const auto capacity = recordsPerShard + 1; // Keep one ring slot empty.
        shards[i].Records = AllocateArray<Shard::Record>(capacity, allocation);
        if (!shards[i].Records)
            return;
        shards[i].Capacity = capacity;
    }
    m_Shards = std::move(shards);
}

InboundStaging::~InboundStaging() = default;

BufferStatus InboundStaging::PushEvent(std::size_t shard, std::uint16_t id, Handle target, BufferSlice payload,
    ProducerKey producer)
{
    if (IsControl(id))
        return BufferStatus::ForbiddenMessage;
    if (shard >= m_ShardCount || (payload.Size != 0 && !payload.Data))
        return BufferStatus::InvalidArgument;
    if (payload.Size > (std::numeric_limits<std::uint16_t>::max)())
        return BufferStatus::InvalidArgument;
    if (m_Schema)
    {
        const auto* meta = m_Schema->FindMessageMeta(id);
        if (!meta || meta->Dir != BufferDir::Inbound || payload.Size < meta->MinWireSize ||
            payload.Size > meta->MaxWireSize)
            return BufferStatus::InvalidSchema;
    }
    if (!m_Shards)
        return BufferStatus::OutOfMemory;

    auto& destination = m_Shards[shard];
    std::size_t next = 0;
    auto* record = destination.Prepare(next);
    if (!record)
        return BufferStatus::Overflow;
    const auto previous = record->PayloadCapacity;
    if (!ReserveArray(record->Payload, record->PayloadCapacity, 0, payload.Size, m_Allocation))
        return BufferStatus::OutOfMemory;
    if (record->PayloadCapacity != previous)
        destination.PayloadBytes.fetch_add(record->PayloadCapacity - previous, std::memory_order_relaxed);

    record->Header = MakeMessageHeader(id, target, static_cast<std::uint16_t>(payload.Size));
    record->Candidate.Producer = producer;
    if (payload.Size != 0)
        std::memcpy(record->Payload.get(), payload.Data, payload.Size);
    record->bReceipt = false;
    destination.Write.store(next, std::memory_order_release);
    return BufferStatus::Ok;
}

BufferStatus InboundStaging::PushReceiptCandidate(std::size_t shard, ActionTicket ticket,
    Core::ActionResult result, ProducerKey producer)
{
    if (shard >= m_ShardCount)
        return BufferStatus::InvalidArgument;
    if (!m_Shards)
        return BufferStatus::OutOfMemory;

    auto& destination = m_Shards[shard];
    std::size_t next = 0;
    auto* record = destination.Prepare(next);
    if (!record)
        return BufferStatus::Overflow;

    record->Candidate = {ticket, result, producer};
    record->bReceipt = true;
    destination.Write.store(next, std::memory_order_release);
    return BufferStatus::Ok;
}

BufferStatus InboundStaging::Drain(void* context, EventConsumer eventConsumer, ReceiptConsumer receiptConsumer,
    RejectedRecord rejected)
{
    return DrainBounded(context, eventConsumer, receiptConsumer, rejected, SIZE_MAX);
}

BufferStatus InboundStaging::DrainBounded(void* context, EventConsumer eventConsumer,
    ReceiptConsumer receiptConsumer, RejectedRecord rejected, std::size_t remaining)
{
    if (m_ShardCount != 0 && !m_Shards)
        return BufferStatus::OutOfMemory;
    // A bounded deterministic barrier accepts all business events or none. Never choose
    // winners by physical worker shard. Reliable receipts are independent of this quota.
    bool rejectEvents = false;
    if (remaining != SIZE_MAX)
    {
        for (std::size_t i = 0; i < m_ShardCount; ++i)
        {
            auto& shard = m_Shards[i];
            shard.DrainEnd = shard.Write.load(std::memory_order_acquire);
            for (auto n = shard.Read.load(std::memory_order_relaxed); n != shard.DrainEnd; n = shard.Advance(n))
            {
                if (shard.Records[n].bReceipt) continue;
                if (remaining == 0) { rejectEvents = true; break; }
                --remaining;
            }
        }
    }
    BufferStatus retry = BufferStatus::Ok;
    for (std::size_t i = 0; i < m_ShardCount; ++i)
    {
        auto& shard = m_Shards[i];
        auto cursor = shard.Read.load(std::memory_order_relaxed);
        const auto end = remaining == SIZE_MAX ? shard.Write.load(std::memory_order_acquire) : shard.DrainEnd;
        while (cursor != end)
        {
            const auto& record = shard.Records[cursor];
            BufferStatus status;
            if (record.bReceipt)
            {
                if (!receiptConsumer)
                    return BufferStatus::InvalidArgument;
                status = receiptConsumer(context, record.Candidate);
            }
            else if (rejectEvents)
                status = BufferStatus::InvalidCapacity;
            else
            {
                if (!eventConsumer)
                    return BufferStatus::InvalidArgument;
                const auto header = record.Header;
                status = eventConsumer(context,
                    {header.MessageId, header.PayloadSize, header.GetTarget(), record.Payload.get()},
                    record.Candidate.Producer);
            }
            if (status == BufferStatus::OutOfMemory || status == BufferStatus::Busy || status == BufferStatus::Overflow)
            {
                retry = status;
                break;
            }
            cursor = shard.Advance(cursor);
            shard.Read.store(cursor, std::memory_order_release);
            if (status != BufferStatus::Ok && rejected)
                rejected(context, status);
        }
    }
    return retry;
}
}

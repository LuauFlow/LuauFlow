// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/generated/Core.buffer.gen.hpp"
#include "luauflow/handle.hpp"

#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <optional>

struct lua_State;

namespace lf
{
enum class BufferStatus : std::uint8_t
{
    Ok,
    InvalidArgument,
    InvalidCapacity,
    ForbiddenMessage,
    Overflow,
    OutOfMemory,
    Busy,
    InvalidFrame,
    InvalidTicket,
    InvalidProducerKey,
    InvalidSchema,
    SchemaHashMismatch,
};

// Optional gate for native queue allocations. Staging can call it concurrently on worker threads.
struct BufferAllocationPolicy
{
    bool (*Allow)(void* context, std::size_t bytes) noexcept = nullptr;
    void* Context = nullptr;
};

// The VM owner can reuse a single protected trampoline for all native allocations.
struct LuauProtectedOperation
{
    void (*Run)(lua_State*, void*);
    void* Context;
};

LF_API int CreateLuauProtectedTrampoline(lua_State* state);

class RawBuffer
{
public:
    static constexpr std::uint32_t DefaultMaxBytes = 64 * 1024;

    LF_API explicit RawBuffer(std::uint32_t initialBytes = 0, std::uint32_t maxBytes = DefaultMaxBytes);
    LF_API ~RawBuffer();
    RawBuffer(const RawBuffer&) = delete;
    RawBuffer& operator=(const RawBuffer&) = delete;

    // Create and operate the VM through the same linked copy of Luau.
    // Release the binding before closing the VM that owns the trampoline reference.
    LF_API BufferStatus BindLuauBuffer(lua_State* state, int protectedTrampolineRef);
    LF_API void ReleaseLuauBuffer();
    LF_API bool PushLuauBuffer(lua_State* state) const;
    LF_API BufferStatus Reserve(std::size_t requiredBytes);
    // For a Luau writer, pushBuffer leaves the current/replacement buffer on state on success.
    LF_API BufferStatus GrowWithLuau(lua_State* state, std::size_t currentCursor,
        std::size_t requiredBytes, bool pushBuffer = false);
    LF_API bool SetSize(std::size_t size);
    LF_API void Reset();

    std::uint8_t* Data() { return m_Data; }
    const std::uint8_t* Data() const { return m_Data; }
    std::size_t Size() const { return m_Size; }
    std::size_t Capacity() const { return m_Capacity; }
    std::size_t MaxBufferBytes() const { return m_MaxBytes; }
    BufferSlice Slice() const { return {m_Data, m_Size}; }

private:
    std::size_t GrowthCapacity(std::size_t requiredBytes) const;

    std::unique_ptr<std::uint8_t[]> m_Owned;
    std::uint8_t* m_Data = nullptr;
    std::size_t m_Size = 0;
    std::size_t m_Capacity = 0;
    std::uint32_t m_MaxBytes;
    lua_State* m_State = nullptr;
    int m_ProtectedTrampolineRef = -1;
    int m_BufferRef = -1;
};

// The source must contain a complete object representation, but may be unaligned.
template<class FieldType>
FieldType ReadUnaligned(const void* src)
{
    static_assert(std::is_trivially_copyable_v<FieldType>);
    alignas(FieldType) std::array<std::byte, sizeof(FieldType)> bytes;
    std::memcpy(bytes.data(), src, bytes.size());
    return std::bit_cast<FieldType>(bytes);
}

struct MessageView
{
    std::uint16_t MessageId = 0;
    std::uint16_t PayloadSize = 0;
    Handle Target;
    const std::uint8_t* Payload = nullptr;

    // The returned object retains its wire layout. Read packed scalars by value.
    // Use ReadField before calling methods on nested fields or passing them by reference.
    template<class T>
    std::optional<T> ReadAs() const
    {
        static_assert(std::is_trivially_copyable_v<T>);
        if constexpr (requires { T::MessageId; T::WireSize; })
        {
            static_assert(T::WireSize == sizeof(T) || (T::WireSize == 0 && std::is_empty_v<T>));
            if (MessageId != T::MessageId || PayloadSize != T::WireSize)
                return std::nullopt;
        }
        else if (PayloadSize != sizeof(T))
        {
            return std::nullopt;
        }
        T value{};
        if (PayloadSize != 0)
        {
            if (!Payload)
                return std::nullopt;
            std::memcpy(std::addressof(value), Payload, PayloadSize);
        }
        return value;
    }

    // outValue must be naturally aligned, such as a standalone field value.
    template<class FieldType>
    bool ReadField(std::size_t byteOffset, FieldType& outValue) const
    {
        static_assert(std::is_trivially_copyable_v<FieldType>);
        if (!Payload || byteOffset > PayloadSize || sizeof(FieldType) > PayloadSize - byteOffset)
            return false;
        std::memcpy(std::addressof(outValue), Payload + byteOffset, sizeof(FieldType));
        return true;
    }
};

struct MigrationResult
{
    Handle NewHandle;
    std::uint16_t NewEpoch = 0;
    gen::Core::MigrationHandoffPolicy Policy = gen::Core::MigrationHandoffPolicy::Cancel;
    ActionTicket ReplacementTicket;
};

struct RuntimeQueueConfig
{
    std::uint32_t ControlCapacity = 65536;
    bool EnableWorkerStaging = true;
    std::uint32_t StagingShardCount = 32;
    std::uint32_t StagingRecordsPerShard = 2048;

    static constexpr RuntimeQueueConfig ObjectOnly(std::uint32_t controls = 65536)
    {
        return {controls, false, 0, 0};
    }
    LF_API bool IsValid() const;
    bool operator==(const RuntimeQueueConfig&) const = default;
};

class InboundBuffer
{
public:
    LF_API InboundBuffer(const SchemaRegistry& schema, HandleRegistry& handles, std::uint64_t runtimeId,
        std::uint32_t maxBufferBytes, std::size_t controlCapacity,
        bool bDeterministicExecution = false, std::uint32_t initialBufferBytes = sizeof(FrameHeader),
        BufferAllocationPolicy allocation = {});
    LF_API ~InboundBuffer();

    LF_API BufferStatus WriteRaw(std::uint16_t messageId, Handle target, BufferSlice payload,
        ProducerKey producer = {});

    template<class T>
    BufferStatus Write(Handle target, const T& payload, ProducerKey producer = {})
    {
        static_assert(std::is_trivially_copyable_v<T>);
        static_assert(T::WireSize == sizeof(T) || (T::WireSize == 0 && std::is_empty_v<T>));
        return WriteRaw(T::MessageId, target,
            {reinterpret_cast<const std::uint8_t*>(&payload), T::WireSize}, producer);
    }

    LF_API BufferStatus QueueSpawn(Handle target, gen::Core::EntitySpawned payload, ProducerKey producer = {});
    LF_API BufferStatus QueueDespawn(Handle target, gen::Core::EntityDespawned payload, ProducerKey producer = {});
    LF_API BufferStatus SubmitActionDone(ActionTicket ticket, gen::Core::ActionResult result,
        ProducerKey producer = {});
    // The caller consumes staged receipt candidates and prepares the new host before rebinding.
    LF_API BufferStatus Rebind(Handle current, HostType newType, std::uint64_t newHostUserData,
        gen::Core::MigrationHandoffPolicy policy, MigrationResult& result, ProducerKey producer = {});
    // Called after registering a fresh outbound action while a migration is still queued.
    LF_API bool AlignPendingMigration(Handle target);

    LF_API BufferStatus FlushToFront(std::uint32_t frameIndex);
    LF_API void EndFrame();
    bool IsControlQueueReady() const { return m_PendingControlQueue != nullptr; }
    BufferSlice Front() const { return m_Front.Size() == 0 ? BufferSlice{} : m_Front.Slice(); }
    RawBuffer& FrontStorage() { return m_Front; }

private:
    friend struct det::ReplayCheckpointAccess;
    friend class Runtime;
    friend struct RuntimeQueueConfig;

    struct PendingEvent
    {
        MessageHeader Header;
        ProducerKey Producer;
        std::size_t Offset;
    };

    struct PendingControl
    {
        MessageHeader Header;
        ProducerKey Producer;
        std::uint8_t Payload[gen::Core::EntitySpawned::WireSize];
    };

    BufferStatus ValidateInput(std::size_t payloadSize, ProducerKey producer) const;
    BufferStatus QueueControl(std::uint16_t id, Handle target, BufferSlice payload, ProducerKey producer);
    void AppendControl(std::uint16_t id, Handle target, BufferSlice payload, ProducerKey producer);
    PendingControl& ControlAt(std::size_t offset);
    PendingControl* FindMigration(Handle target);
    MessageView ViewEvent(const PendingEvent& event) const;
    void DeliverControl(const PendingControl& control);
    void Consume(std::size_t controls, std::size_t events);
    BufferStatus FlushFifo(std::uint32_t frameIndex);
    BufferStatus SortByEntity(std::uint32_t frameIndex);
    void FinalizeFront(std::uint32_t frameIndex, std::size_t size, std::size_t count, bool bHasDebug);

    struct SortEntry
    {
        MessageView View;
        ProducerKey Producer;
        std::size_t Index;
    };

    const SchemaRegistry& m_Schema;
    HandleRegistry& m_Handles;
    std::uint64_t m_RuntimeId;
    bool m_Deterministic;
    RawBuffer m_Front;
    BufferAllocationPolicy m_Allocation;
    std::unique_ptr<PendingControl[]> m_PendingControlQueue;
    std::size_t m_ControlCapacity;
    std::size_t m_ControlHead = 0;
    std::size_t m_ControlCount = 0;
    std::unique_ptr<std::size_t[]> m_MigrationIndices;
    std::size_t m_MigrationCapacity = 0;
    std::unique_ptr<PendingEvent[]> m_NextEvents;
    std::size_t m_EventCapacity = 0;
    std::size_t m_EventHead = 0;
    std::size_t m_EventEnd = 0;
    std::unique_ptr<std::uint8_t[]> m_NextPayload;
    std::size_t m_PayloadCapacity = 0;
    std::size_t m_PayloadSize = 0;
    std::unique_ptr<SortEntry[]> m_SortEntries;
    std::size_t m_SortCapacity = 0;
};

class OutboundBuffer
{
public:
    LF_API explicit OutboundBuffer(std::uint32_t initialBytes = 0,
        std::uint32_t maxBytes = RawBuffer::DefaultMaxBytes);
    LF_API BufferStatus Validate(std::size_t bytesWritten, std::uint32_t yieldedMsgCount,
        const SchemaRegistry& schema);
    // First call uses offset = sizeof(FrameHeader).
    LF_API bool ReadNext(std::size_t& offset, MessageView& message) const;
    LF_API std::optional<std::uint64_t> ComputeHash() const;
    LF_API void Reset();
    BufferSlice View() const
    {
        if (m_ValidatedBytes == 0 || m_Storage.Size() != m_ValidatedBytes)
            return {};
        return {m_Storage.Data(), m_ValidatedBytes};
    }
    RawBuffer& Storage() { return m_Storage; }

private:
    RawBuffer m_Storage;
    std::size_t m_ValidatedBytes = 0;
};

struct ReceiptCandidate
{
    ActionTicket Ticket;
    gen::Core::ActionResult Result;
    ProducerKey Producer;
};

class InboundStaging
{
public:
    using EventConsumer = BufferStatus (*)(void*, MessageView, ProducerKey);
    using ReceiptConsumer = BufferStatus (*)(void*, ReceiptCandidate);
    using RejectedRecord = void (*)(void*, BufferStatus);

    LF_API InboundStaging(std::size_t shardCount, std::size_t recordsPerShard,
        BufferAllocationPolicy allocation = {}, const SchemaRegistry* schema = nullptr);
    LF_API ~InboundStaging();
    InboundStaging(const InboundStaging&) = delete;
    InboundStaging& operator=(const InboundStaging&) = delete;

    std::size_t GetShardCount() const { return m_ShardCount; }

    // Assign one writer to each shard. The main thread can drain while workers publish.
    LF_API BufferStatus PushEvent(std::size_t shard, std::uint16_t id, Handle target, BufferSlice payload,
        ProducerKey producer = {});
    LF_API BufferStatus PushReceiptCandidate(std::size_t shard, ActionTicket ticket,
        gen::Core::ActionResult result, ProducerKey producer = {});
    // Callbacks borrow records during the call. Resource failures retain the record for retry.
    LF_API BufferStatus Drain(void* context, EventConsumer eventConsumer, ReceiptConsumer receiptConsumer,
        RejectedRecord rejected = nullptr);

private:
    friend class Runtime;
    friend struct RuntimeQueueConfig;
    void MemoryUsage(std::uint64_t& shards, std::uint64_t& records, std::uint64_t& payloads) const;
    BufferStatus DrainBounded(void* context, EventConsumer events, ReceiptConsumer receipts,
        RejectedRecord rejected, std::size_t remaining);
    struct Shard;
    BufferAllocationPolicy m_Allocation;
    std::unique_ptr<Shard[]> m_Shards;
    std::size_t m_ShardCount;
    const SchemaRegistry* m_Schema;
};
}

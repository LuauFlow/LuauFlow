// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/export.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>

namespace lf
{
using NameId = std::uint32_t;

enum class HostType : std::uint8_t { Invalid = 0, Actor = 1, Mass = 2, Virtual = 3, Custom = 128 };

struct Handle
{
    static constexpr std::uint32_t IndexMask = 0xFFFFFFu;
    static constexpr std::uint64_t EntityIdMask = 0xFFFFFFFFFFFFull;

    std::uint64_t Raw = 0;

    constexpr HostType GetHostType() const { return static_cast<HostType>(Raw >> 56); }
    constexpr std::uint32_t GetSlot() const { return static_cast<std::uint32_t>(Raw & IndexMask); }
    constexpr std::uint32_t GetGeneration() const { return static_cast<std::uint32_t>((Raw >> 24) & IndexMask); }
    constexpr std::uint64_t GetEntityId() const { return Raw & EntityIdMask; }
    constexpr bool IsZero() const { return Raw == 0; }
    constexpr bool IsValid() const { return GetHostType() != HostType::Invalid; }
    constexpr Handle WithHostType(HostType host) const
    {
        return {(static_cast<std::uint64_t>(host) << 56) | (Raw & 0x00FFFFFFFFFFFFFFull)};
    }
    constexpr bool operator==(const Handle&) const = default;
};

#pragma pack(push, 1)
struct Vec3f
{
    float X = 0;
    float Y = 0;
    float Z = 0;
};
#pragma pack(pop)

struct Fixed
{
    static constexpr std::int64_t Scale = 10000;
    static constexpr std::int64_t MaxRaw = 1LL << 53;
    static constexpr std::int64_t MinRaw = -MaxRaw;

    std::int64_t Raw = 0;
    constexpr bool IsInValidRange() const { return Raw >= MinRaw && Raw <= MaxRaw; }
};

struct FixedVec3
{
    Fixed X;
    Fixed Y;
    Fixed Z;

    constexpr bool IsInValidRange() const
    {
        return X.IsInValidRange() && Y.IsInValidRange() && Z.IsInValidRange();
    }
};

enum class BufferDir : std::uint8_t { Inbound = 0, Outbound = 1 };
enum class DispatchMode : std::uint8_t { None = 0, HostExecutor = 1, Range = 2 };
enum class LogLevel : std::uint8_t { Debug, Info, Warning, Error, Fatal };

using PayloadValidatorFn = bool (*)(const std::uint8_t*, std::uint16_t) noexcept;
using HandleVisitorFn = bool (*)(std::uint16_t offset, Handle wire, bool required, void* context) noexcept;
using VisitHandlesFn = bool (*)(const std::uint8_t*, std::uint16_t, HandleVisitorFn, void*) noexcept;

template<class T>
T WireLoad(const std::uint8_t* bytes) noexcept
{
    static_assert(std::is_trivially_copyable_v<T>);
    T value;
    std::memcpy(&value, bytes, sizeof(T));
    return value;
}

inline bool WireZero(const std::uint8_t* bytes, std::size_t size) noexcept
{
    for (std::size_t index = 0; index < size; ++index)
        if (bytes[index] != 0)
            return false;
    return true;
}

// Registration takes an owned copy. Offsets are generated from the same
// fixed-width layout as ValidatePayload, never supplied by a script.
struct MapField
{
    std::string_view Name;
    std::string_view Kind;
    std::uint16_t Offset, Width;
    bool Required;
};

struct MessageMeta
{
    std::uint16_t MessageId;
    BufferDir Dir;
    std::uint16_t PrefixSize;
    std::uint16_t MinWireSize;
    std::uint16_t MaxWireSize;
    bool HasAsyncToken;
    std::uint16_t TokenOffset;
    DispatchMode Dispatch;
    PayloadValidatorFn ValidatePayload = nullptr;
    VisitHandlesFn VisitHandles = nullptr;
    bool HasRequiredHandles = false;
    // Exact generated fixed-layout descriptor. Empty means row dispatch only.
    std::string_view BatchLayout{};
    std::span<const MapField> MapFields{}; // empty for unsupported or control messages

    bool AcceptsPayload(const std::uint8_t* payload, std::size_t size) const noexcept
    {
        if (size < MinWireSize || size > MaxWireSize || (size != 0 && !payload))
            return false;
        const auto wireSize = static_cast<std::uint16_t>(size);
        if (ValidatePayload)
            return ValidatePayload(payload, wireSize);
        return !HasRequiredHandles || (VisitHandles && VisitHandles(payload, wireSize,
            [](std::uint16_t, Handle handle, bool required, void*) noexcept
            {
                return !required || handle.GetEntityId() != 0;
            }, nullptr));
    }
};

struct FlagExtension
{
    std::string_view Module;
    std::string_view Flags;
    std::uint32_t Mask;
};

struct ActionTicket
{
    std::uint64_t RuntimeId = 0;
    lf::Handle Handle;
    std::uint32_t Token = 0;
    std::uint16_t StartEpoch = 0;
    std::uint16_t Reserved = 0;
};

struct FrameHeader
{
    static constexpr std::uint32_t ExpectedMagic = 0x4642464C;
    static constexpr std::uint16_t ExpectedWireVersion = 1;
    static constexpr std::uint16_t DirectionFlag = 1;
    static constexpr std::uint16_t SortedFlag = 2;
    static constexpr std::uint16_t DebugFlag = 4;

    std::uint32_t Magic = ExpectedMagic;
    std::uint16_t WireVersion = ExpectedWireVersion;
    std::uint16_t Flags = 0;
    std::uint32_t SchemaHashLo = 0;
    std::uint32_t SchemaHashHi = 0;
    std::uint32_t FrameIndex = 0;
    std::uint32_t MessageCount = 0;
    std::uint32_t PayloadBytes = 0;
    std::uint32_t Reserved = 0;
};

struct MessageHeader
{
    std::uint16_t MessageId = 0;
    std::uint16_t PayloadSize = 0;
    std::uint32_t TargetLo = 0;
    std::uint32_t TargetHi = 0;

    constexpr Handle GetTarget() const { return {(std::uint64_t{TargetHi} << 32) | TargetLo}; }
};

struct BufferSlice
{
    const std::uint8_t* Data = nullptr;
    std::size_t Size = 0;
};

enum class ProducerDomain : std::uint8_t
{
    LockstepPlayerInput = 0,
    SystemLifecycle = 1,
    DeterministicSimEntity = 2,
};

struct ProducerKey
{
    std::uint64_t ProducerId = 0;
    std::uint32_t LocalSeq = 0;

    static constexpr ProducerKey Make(ProducerDomain domain, std::uint64_t id, std::uint32_t seq)
    {
        return {(static_cast<std::uint64_t>(domain) << 56) | (id & 0x00FFFFFFFFFFFFFFull), seq};
    }
};

inline constexpr std::uint64_t Fnv1a64Offset = 0xCBF29CE484222325ull;
inline constexpr std::uint64_t Fnv1a64Prime = 0x100000001B3ull;

constexpr std::uint64_t Fnv1a64Byte(std::uint64_t hash, std::uint8_t byte)
{
    return (hash ^ byte) * Fnv1a64Prime;
}

constexpr std::uint64_t Fnv1a64(BufferSlice bytes, std::uint64_t hash = Fnv1a64Offset)
{
    for (std::size_t i = 0; i < bytes.Size; ++i)
        hash = Fnv1a64Byte(hash, bytes.Data[i]);
    return hash;
}

constexpr std::uint64_t Fnv1a64(std::string_view bytes, std::uint64_t hash = Fnv1a64Offset)
{
    for (const char byte : bytes)
        hash = Fnv1a64Byte(hash, static_cast<std::uint8_t>(byte));
    return hash;
}

constexpr std::uint64_t Fnv1a64U32LE(std::uint64_t hash, std::uint32_t value)
{
    for (unsigned shift = 0; shift < 32; shift += 8)
        hash = Fnv1a64Byte(hash, static_cast<std::uint8_t>(value >> shift));
    return hash;
}

static_assert(std::endian::native == std::endian::little);
static_assert(std::is_trivially_copyable_v<NameId> && sizeof(NameId) == 4);
static_assert(std::is_trivially_copyable_v<Handle> && sizeof(Handle) == 8);
static_assert(std::is_trivially_copyable_v<Vec3f> && sizeof(Vec3f) == 12);
static_assert(std::is_trivially_copyable_v<Fixed> && sizeof(Fixed) == 8);
static_assert(std::is_trivially_copyable_v<FixedVec3> && sizeof(FixedVec3) == 24);
static_assert(std::is_trivially_copyable_v<ActionTicket> && sizeof(ActionTicket) == 24);
static_assert(offsetof(ActionTicket, Handle) == 8 && offsetof(ActionTicket, Token) == 16);
static_assert(offsetof(ActionTicket, StartEpoch) == 20 && offsetof(ActionTicket, Reserved) == 22);
static_assert(std::is_trivially_copyable_v<FrameHeader> && sizeof(FrameHeader) == 32);
static_assert(offsetof(FrameHeader, WireVersion) == 4 && offsetof(FrameHeader, Flags) == 6);
static_assert(offsetof(FrameHeader, SchemaHashLo) == 8 && offsetof(FrameHeader, SchemaHashHi) == 12);
static_assert(offsetof(FrameHeader, FrameIndex) == 16 && offsetof(FrameHeader, MessageCount) == 20);
static_assert(offsetof(FrameHeader, PayloadBytes) == 24 && offsetof(FrameHeader, Reserved) == 28);
static_assert(std::is_trivially_copyable_v<MessageHeader> && sizeof(MessageHeader) == 12);
static_assert(offsetof(MessageHeader, PayloadSize) == 2 && offsetof(MessageHeader, TargetLo) == 4);
static_assert(offsetof(MessageHeader, TargetHi) == 8);
}

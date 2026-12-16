// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/types.hpp"

#include <vector>

namespace lf
{
namespace det { struct ReplayCheckpointAccess; }

struct InFlightActionSlot
{
    std::uint32_t ActiveToken = 0;
    Handle ActiveHandle;
    std::uint16_t ActiveEpoch = 0;
    std::uint16_t LastDispatchedEpoch = 0;
    bool bCompleted = false;
    bool bTerminalDeliveredToLuau = false;
    bool bCancelledByScript = false;
    bool bHostCancelDelivered = false; // Acknowledgement only, never grants completion rights.
    bool bDeniedByPolicy = false; // The current action never entered the simulator or a host.
};

struct ResolvedHandle
{
    lf::Handle Handle;
    std::uint16_t HostEpoch = 0;
    std::uint64_t HostUserData = 0;
    NameId ScriptName = 0;
};

class HandleRegistry
{
public:
    LF_API Handle Allocate(HostType type, std::uint64_t hostUserData = 0, NameId scriptName = 0);
    LF_API bool Destroy(Handle handle);
    LF_API ResolvedHandle ResolveById(std::uint64_t entityId) const;
    LF_API bool IsValidExact(Handle handle) const;
    LF_API Handle Rebind(Handle handle, HostType newType, std::uint64_t newHostUserData,
        std::uint16_t& outNewEpoch);

    // Borrowed slot pointers are valid until the next registry mutation.
    LF_API InFlightActionSlot* FindInFlight(Handle handle);
    LF_API const InFlightActionSlot* FindInFlight(Handle handle) const;

private:
    friend class Runtime;
    friend struct det::ReplayCheckpointAccess;

    static constexpr std::uint32_t NoFreeSlot = Handle::IndexMask + 1u;

    struct Slot
    {
        std::uint32_t Generation = 1;
        std::uint32_t NextFree = NoFreeSlot;
        HostType Type = HostType::Invalid;
        std::uint16_t HostEpoch = 0;
        std::uint64_t HostUserData = 0;
        NameId ScriptName = 0;
        InFlightActionSlot Action;
    };

    std::vector<Slot> m_Slots;
    std::uint32_t m_FreeHead = NoFreeSlot;
};
}

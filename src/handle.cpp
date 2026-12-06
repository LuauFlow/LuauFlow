// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/handle.hpp"

namespace lf
{
Handle HandleRegistry::Allocate(HostType type, std::uint64_t hostUserData, NameId scriptName)
{
    if (type == HostType::Invalid)
        return {};

    std::uint32_t index = m_FreeHead;
    if (index == NoFreeSlot)
    {
        if (m_Slots.size() == NoFreeSlot)
            return {};
        index = static_cast<std::uint32_t>(m_Slots.size());
        m_Slots.emplace_back();
    }
    else
    {
        m_FreeHead = m_Slots[index].NextFree;
    }

    Slot& slot = m_Slots[index];
    slot.NextFree = NoFreeSlot;
    slot.Type = type;
    slot.HostEpoch = 1;
    slot.HostUserData = hostUserData;
    slot.ScriptName = scriptName;
    return Handle{(std::uint64_t{slot.Generation} << 24) | index}.WithHostType(type);
}

bool HandleRegistry::Destroy(Handle handle)
{
    if (!IsValidExact(handle))
        return false;

    Slot& slot = m_Slots[handle.GetSlot()];
    slot.Generation = slot.Generation == Handle::IndexMask ? 1u : slot.Generation + 1u;
    slot.Type = HostType::Invalid;
    slot.Action = {};
    slot.NextFree = m_FreeHead;
    m_FreeHead = handle.GetSlot();
    return true;
}

ResolvedHandle HandleRegistry::ResolveById(std::uint64_t entityId) const
{
    const Handle input{entityId & Handle::EntityIdMask};
    const auto index = input.GetSlot();
    if (index >= m_Slots.size())
        return {};

    const Slot& slot = m_Slots[index];
    if (slot.Type == HostType::Invalid || input.GetGeneration() != slot.Generation)
        return {};

    return {input.WithHostType(slot.Type), slot.HostEpoch, slot.HostUserData, slot.ScriptName};
}

bool HandleRegistry::IsValidExact(Handle handle) const
{
    return !handle.IsZero() && ResolveById(handle.GetEntityId()).Handle == handle;
}

Handle HandleRegistry::Rebind(Handle handle, HostType newType, std::uint64_t newHostUserData,
    std::uint16_t& outNewEpoch)
{
    outNewEpoch = 0;
    if (newType == HostType::Invalid || !IsValidExact(handle))
        return {};

    Slot& slot = m_Slots[handle.GetSlot()];
    if (++slot.HostEpoch == 0)
        slot.HostEpoch = 1;
    slot.Type = newType;
    slot.HostUserData = newHostUserData;
    outNewEpoch = slot.HostEpoch;
    return handle.WithHostType(newType);
}

InFlightActionSlot* HandleRegistry::FindInFlight(Handle handle)
{
    return IsValidExact(handle) ? &m_Slots[handle.GetSlot()].Action : nullptr;
}

const InFlightActionSlot* HandleRegistry::FindInFlight(Handle handle) const
{
    return IsValidExact(handle) ? &m_Slots[handle.GetSlot()].Action : nullptr;
}
}

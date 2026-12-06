// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/types.hpp"

#include <string>
#include <vector>

namespace lf
{
#pragma pack(push, 1)
struct SyncedState
{
    std::uint32_t StateFlags = 0;
    std::uint8_t Stance = 0;
    std::uint8_t ActionId = 0;
    std::uint8_t ActionCounter = 0;
    std::uint8_t Reserved = 0;
    Handle LookAt;

    bool operator==(const SyncedState& other) const
    {
        return StateFlags == other.StateFlags && Stance == other.Stance && ActionId == other.ActionId &&
            ActionCounter == other.ActionCounter && Reserved == other.Reserved && LookAt.Raw == other.LookAt.Raw;
    }
};
#pragma pack(pop)

static_assert(std::is_trivially_copyable_v<SyncedState> && sizeof(SyncedState) == 16);
static_assert(offsetof(SyncedState, LookAt) == 8);

struct ActionCatalogEntry
{
    NameId Name = 0;
    std::uint8_t ActionId = 0;
    std::uint32_t DurationMs = 0;
};

class ActionCatalog
{
public:
    LF_API bool Register(ActionCatalogEntry entry, std::string_view utf8Name);
    LF_API void Freeze();
    LF_API const ActionCatalogEntry* FindByNameId(NameId name) const;
    LF_API std::uint64_t ComputeHash() const;
    bool IsFrozen() const { return m_Frozen; }

private:
    struct NamedEntry
    {
        std::string Utf8Name;
        ActionCatalogEntry Entry;
    };

    std::vector<NamedEntry> m_Entries;
    bool m_Frozen = false;
};
}

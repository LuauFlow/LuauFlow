// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/presentation.hpp"

#include <algorithm>

namespace lf
{
bool ActionCatalog::Register(ActionCatalogEntry entry, std::string_view utf8Name)
{
    if (m_Frozen || entry.Name == 0 || entry.ActionId == 0 || utf8Name.empty() ||
        utf8Name.find('\0') != std::string_view::npos)
        return false;

    if (std::any_of(m_Entries.begin(), m_Entries.end(), [entry](const NamedEntry& named) {
            return named.Entry.Name == entry.Name || named.Entry.ActionId == entry.ActionId;
        }))
        return false;

    const auto position = std::lower_bound(m_Entries.begin(), m_Entries.end(), utf8Name,
        [](const NamedEntry& named, std::string_view name) { return named.Utf8Name < name; });
    if (position != m_Entries.end() && position->Utf8Name == utf8Name)
        return false;

    m_Entries.insert(position, {std::string(utf8Name), entry});
    return true;
}

void ActionCatalog::Freeze()
{
    m_Frozen = true;
}

const ActionCatalogEntry* ActionCatalog::FindByNameId(NameId name) const
{
    const auto found = std::find_if(m_Entries.begin(), m_Entries.end(), [name](const NamedEntry& named) {
        return named.Entry.Name == name;
    });
    return found == m_Entries.end() ? nullptr : &found->Entry;
}

std::uint64_t ActionCatalog::ComputeHash() const
{
    std::uint64_t hash = Fnv1a64Offset;
    for (const NamedEntry& named : m_Entries)
    {
        hash = Fnv1a64(named.Utf8Name, hash);
        hash = Fnv1a64Byte(hash, 0);
        hash = Fnv1a64Byte(hash, named.Entry.ActionId);
        hash = Fnv1a64U32LE(hash, named.Entry.DurationMs);
    }
    return hash;
}
}

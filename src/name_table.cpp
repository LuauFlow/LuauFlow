// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/name_table.hpp"

#include <limits>

namespace lf
{
NameId NameTable::Intern(std::string_view utf8Name)
{
    if (utf8Name.empty())
        return 0;
    if (const NameId id = Find(utf8Name); id != 0)
        return id;
    const auto base = m_Source ? m_Source->m_Names.size() : 0;
    if (m_Frozen || base + m_Names.size() == (std::numeric_limits<NameId>::max)())
        return 0;

    const auto id = static_cast<NameId>(base + m_Names.size() + 1);
    const auto entry = m_Ids.emplace(utf8Name, id).first;
    m_Names.emplace_back(entry->first);
    ++m_Revision;
    return id;
}

NameId NameTable::Find(std::string_view utf8Name) const
{
    if (m_Source)
        if (const auto id = m_Source->Find(utf8Name))
            return id;
    const auto entry = m_Ids.find(utf8Name);
    return entry == m_Ids.end() ? 0 : entry->second;
}

std::string_view NameTable::GetName(NameId id) const
{
    if (m_Source)
    {
        const auto base = m_Source->m_Names.size();
        if (id <= base)
            return m_Source->GetName(id);
        id -= static_cast<NameId>(base);
    }
    return id != 0 && id <= m_Names.size() ? m_Names[id - 1] : std::string_view{};
}

void NameTable::Freeze()
{
    if (!m_Frozen)
    {
        m_Frozen = true;
        ++m_Revision;
    }
}

NameTable::NameTable(CandidateTag, const NameTable& source)
    : m_Source(&source), m_SourceRevision(source.m_Revision), m_Frozen(source.m_Frozen)
{}

NameTable NameTable::CreateCandidate() const
{
    return NameTable(CandidateTag{}, *this);
}

bool NameTable::CommitCandidate(NameTable&& candidate)
{
    if (candidate.m_Source != this || candidate.m_SourceRevision != m_Revision)
        return false;
    m_Names.reserve(m_Names.size() + candidate.m_Names.size());
    m_Ids.merge(candidate.m_Ids);
    for (const auto name : candidate.m_Names)
        m_Names.push_back(name);
    candidate.m_Names.clear();
    m_Frozen = candidate.m_Frozen;
    candidate.m_Source = nullptr;
    ++m_Revision;
    ++candidate.m_Revision;
    return true;
}
}

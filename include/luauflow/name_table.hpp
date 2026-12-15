// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/types.hpp"

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace lf
{
class NameTable
{
public:
    NameTable() = default;
    NameTable(const NameTable&) = delete;
    NameTable& operator=(const NameTable&) = delete;

    LF_API NameId Intern(std::string_view utf8Name);
    LF_API NameId Find(std::string_view utf8Name) const;
    LF_API std::string_view GetName(NameId id) const;
    LF_API void Freeze();
    std::size_t Count() const { return m_Names.size() + (m_Source ? m_Source->m_Names.size() : 0); }
    bool IsFrozen() const { return m_Frozen; }

    // Candidates borrow existing IDs and stage only their own additions.
    LF_API NameTable CreateCandidate() const;
    LF_API bool CommitCandidate(NameTable&& candidate);

private:
    struct NameHash
    {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const
        {
            return std::hash<std::string_view>{}(name);
        }
    };

    struct CandidateTag {};
    NameTable(CandidateTag, const NameTable& source);

    std::unordered_map<std::string, NameId, NameHash, std::equal_to<>> m_Ids;
    std::vector<std::string_view> m_Names;
    const NameTable* m_Source = nullptr;
    std::uint64_t m_SourceRevision = 0;
    std::uint64_t m_Revision = 0;
    bool m_Frozen = false;
};
}

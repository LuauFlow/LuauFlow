// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/types.hpp"

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace lf
{
enum class SchemaStatus : std::uint8_t
{
    Ok,
    Frozen,
    InvalidModuleName,
    DuplicateModule,
    DuplicateMessageId,
    InvalidMessageMeta,
    FlagConflict,
    MissingCore,
    MissingImport,
    NonDeterministicModule,
};

struct SchemaModuleView
{
    std::string_view Name;
    std::uint64_t Hash = 0;
    bool bDeterministic = false;
};

class SchemaRegistry
{
public:
    // Registration errors are retained because generated RegisterSchema functions return void.
    LF_API SchemaStatus Register(std::string_view name, std::uint64_t hash,
        std::span<const std::string_view> imports, bool bDeterministic,
        std::span<const MessageMeta> messages, std::span<const FlagExtension> flagExtensions);
    LF_API SchemaStatus Finalize(bool bDeterministicExecution);
    LF_API const MessageMeta* FindMessageMeta(std::uint16_t messageId) const;
    std::uint16_t GetMaxHandlePayloadSize() const { return m_MaxHandlePayloadSize; }
    LF_API SchemaModuleView GetModule(std::size_t index) const;
    std::size_t GetModuleCount() const { return m_Modules.size(); }
    std::uint64_t GetCombinedHash() const { return m_CombinedHash; }
    bool IsFinalized() const { return m_Finalized; }

private:
    struct Module
    {
        std::string Name;
        std::uint64_t Hash;
        bool bDeterministic;
        std::vector<std::string> Imports;
        std::vector<MapField> Fields;
        std::vector<std::string> Layouts; // backing storage for registered MessageMeta views
    };

    using MessagePage = std::array<std::optional<MessageMeta>, 256>;
    using FlagTarget = std::pair<std::string, std::string>;

    bool HasModule(std::string_view name) const;

    std::array<std::unique_ptr<MessagePage>, 256> m_MessagePages;
    std::vector<Module> m_Modules;
    std::map<FlagTarget, std::uint32_t> m_FlagMasks;
    std::uint64_t m_CombinedHash = 0;
    std::uint16_t m_MaxHandlePayloadSize = 0;
    SchemaStatus m_RegistrationError = SchemaStatus::Ok;
    bool m_Finalized = false;
};
}

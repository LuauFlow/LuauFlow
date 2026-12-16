// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/schema.hpp"

#include <algorithm>
#include <bitset>

namespace lf
{
bool SchemaRegistry::HasModule(std::string_view name) const
{
    return std::any_of(m_Modules.begin(), m_Modules.end(),
        [name](const Module& module) { return module.Name == name; });
}

SchemaStatus SchemaRegistry::Register(std::string_view name, std::uint64_t hash,
    std::span<const std::string_view> imports, bool bDeterministic,
    std::span<const MessageMeta> messages, std::span<const FlagExtension> flagExtensions)
{
    if (m_Finalized)
        return SchemaStatus::Frozen;
    if (m_RegistrationError != SchemaStatus::Ok)
        return m_RegistrationError;

    if (name.empty() || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_")
        != std::string_view::npos)
        return m_RegistrationError = SchemaStatus::InvalidModuleName;
    if (HasModule(name))
        return m_RegistrationError = SchemaStatus::DuplicateModule;

    std::bitset<65536> localIds;
    for (const MessageMeta& message : messages)
    {
        if (localIds.test(message.MessageId) || FindMessageMeta(message.MessageId))
            return m_RegistrationError = SchemaStatus::DuplicateMessageId;
        localIds.set(message.MessageId);
        if (!message.MapFields.empty())
        {
            if (message.HasAsyncToken || message.MinWireSize != message.PrefixSize ||
                message.MaxWireSize != message.PrefixSize)
                return m_RegistrationError = SchemaStatus::InvalidMessageMeta;
            std::size_t offset = 0;
            for (const auto& field : message.MapFields)
            {
                const auto k = field.Kind;
                const unsigned width = k == "u8" || k == "i8" || k == "bool" ? 1u :
                    k == "u16" || k == "i16" ? 2u :
                    k == "u32" || k == "i32" || k == "name" || k == "f32" ? 4u :
                    k == "handle" || k == "fixed" || k == "f64" ? 8u : 0u;
                if (!width || field.Width != width || field.Offset != offset || field.Name.empty() ||
                    (field.Required && k != "handle"))
                    return m_RegistrationError = SchemaStatus::InvalidMessageMeta;
                offset += width;
            }
            if (offset != message.PrefixSize) return m_RegistrationError = SchemaStatus::InvalidMessageMeta;
        }

        if (message.MessageId == 0 || (message.Dir != BufferDir::Inbound && message.Dir != BufferDir::Outbound) ||
            message.PrefixSize > message.MinWireSize || message.MinWireSize > message.MaxWireSize ||
            (!message.ValidatePayload && (message.PrefixSize != message.MinWireSize ||
                message.MinWireSize != message.MaxWireSize)) ||
            (!message.BatchLayout.empty() && (message.HasAsyncToken || !message.PrefixSize ||
                message.MinWireSize != message.PrefixSize || message.MaxWireSize != message.PrefixSize)) ||
            (message.HasRequiredHandles && !message.ValidatePayload && !message.VisitHandles) ||
            (message.HasAsyncToken && (message.Dir != BufferDir::Outbound ||
                std::size_t{message.TokenOffset} + sizeof(std::uint32_t) > message.PrefixSize)))
            return m_RegistrationError = SchemaStatus::InvalidMessageMeta;
    }

    std::map<FlagTarget, std::uint32_t> localMasks;
    for (const FlagExtension& extension : flagExtensions)
    {
        const FlagTarget target{std::string(extension.Module), std::string(extension.Flags)};
        auto& localMask = localMasks[target];
        const auto existing = m_FlagMasks.find(target);
        if ((localMask & extension.Mask) != 0 ||
            (existing != m_FlagMasks.end() && (existing->second & extension.Mask) != 0))
            return m_RegistrationError = SchemaStatus::FlagConflict;
        localMask |= extension.Mask;
    }

    Module module{std::string(name), hash, bDeterministic, {}, {}, {}};
    module.Imports.reserve(imports.size());
    for (const std::string_view dependency : imports)
        module.Imports.emplace_back(dependency);
    m_Modules.push_back(std::move(module));
    auto& layouts = m_Modules.back().Layouts;
    auto& fields = m_Modules.back().Fields;
    std::size_t fieldCount = 0;
    for (const auto& message : messages) fieldCount += message.MapFields.size();
    fields.reserve(fieldCount);
    layouts.reserve(messages.size() + fieldCount * 2); // keep short string addresses stable

    for (const MessageMeta& message : messages)
    {
        auto& page = m_MessagePages[message.MessageId >> 8];
        if (!page)
            page = std::make_unique<MessagePage>();
        auto& entry = (*page)[message.MessageId & 0xFFu];
        entry = message;
        if (!message.MapFields.empty())
        {
            const auto start = fields.size();
            for (const auto& field : message.MapFields)
                fields.push_back({layouts.emplace_back(field.Name), layouts.emplace_back(field.Kind),
                                  field.Offset, field.Width, field.Required});
            entry->MapFields = std::span<const MapField>(fields).subspan(start);
        }
        if (!message.BatchLayout.empty())
            entry->BatchLayout = layouts.emplace_back(message.BatchLayout);
        if (message.Dir == BufferDir::Outbound && message.VisitHandles)
            m_MaxHandlePayloadSize = (std::max)(m_MaxHandlePayloadSize, message.MaxWireSize);
    }
    for (const auto& [target, mask] : localMasks)
        m_FlagMasks[target] |= mask;

    return SchemaStatus::Ok;
}

SchemaStatus SchemaRegistry::Finalize(bool bDeterministicExecution)
{
    if (m_RegistrationError != SchemaStatus::Ok)
        return m_RegistrationError;
    if (!HasModule("Core"))
        return SchemaStatus::MissingCore;

    for (const Module& module : m_Modules)
    {
        if (bDeterministicExecution && !module.bDeterministic)
            return SchemaStatus::NonDeterministicModule;
        for (const std::string& dependency : module.Imports)
            if (!HasModule(dependency))
                return SchemaStatus::MissingImport;
    }

    if (m_Finalized)
        return SchemaStatus::Ok;

    std::sort(m_Modules.begin(), m_Modules.end(),
        [](const Module& lhs, const Module& rhs) { return lhs.Name < rhs.Name; });
    constexpr char hex[] = "0123456789ABCDEF";
    std::uint64_t hash = Fnv1a64Offset;
    for (const Module& module : m_Modules)
    {
        hash = Fnv1a64Byte(Fnv1a64(module.Name, hash), '=');
        for (int shift = 60; shift >= 0; shift -= 4)
            hash = Fnv1a64Byte(hash, static_cast<std::uint8_t>(hex[(module.Hash >> shift) & 0xFu]));
        hash = Fnv1a64Byte(hash, '\n');
    }
    m_CombinedHash = hash;
    m_Finalized = true;
    return SchemaStatus::Ok;
}

const MessageMeta* SchemaRegistry::FindMessageMeta(std::uint16_t messageId) const
{
    const auto& page = m_MessagePages[messageId >> 8];
    if (!page)
        return nullptr;
    const auto& entry = (*page)[messageId & 0xFFu];
    return entry ? &*entry : nullptr;
}

SchemaModuleView SchemaRegistry::GetModule(std::size_t index) const
{
    if (index >= m_Modules.size())
        return {};
    const Module& module = m_Modules[index];
    return {module.Name, module.Hash, module.bDeterministic};
}
}

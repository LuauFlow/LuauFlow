// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/runtime.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace lf
{
thread_local Runtime* Runtime::s_ActiveStep = nullptr;
thread_local unsigned Runtime::s_CallbackDepth = 0;

namespace
{
template<typename T> void Canonicalize(std::vector<T>& values)
{
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}
struct Fingerprint
{
    std::uint64_t Value = 14695981039346656037ull;
    void Byte(std::uint8_t v) { Value = (Value ^ v) * 1099511628211ull; }
    void Number(std::uint64_t value)
    {
        for (unsigned i = 0; i != 8; ++i)
            Byte(static_cast<std::uint8_t>(value >> (8 * i)));
    }
    void Names(const std::vector<std::string>& names)
    {
        Number(names.size());
        for (const auto& name : names)
        {
            Number(name.size());
            for (auto ch : name)
                Byte(static_cast<std::uint8_t>(ch));
        }
    }
};
}

bool Runtime::SetPolicy(const RuntimePolicy& p)
{
    if (!CanRegister() || m_State != RuntimeState::Uninitialized || p.Load > ScriptLoadPolicy::PreferVerifiedBytecode)
        return false;
    const auto invalid = [](const char* name) { return !name || !*name; };
    if (std::any_of(p.Modules.begin(), p.Modules.end(), invalid) ||
        std::any_of(p.Queries.begin(), p.Queries.end(), invalid))
        return false;
    for (const auto* module : p.Modules)
    {
        const std::string_view name(module);
        if (!name.starts_with('@') || name.find('/') == name.npos || name.find("..") != name.npos)
            return false;
    }
    m_AllowedModules.assign(p.Modules.begin(), p.Modules.end());
    m_AllowedQueries.assign(p.Queries.begin(), p.Queries.end());
    m_AllowedIntents.assign(p.Intents.begin(), p.Intents.end());
    Canonicalize(m_AllowedModules);
    Canonicalize(m_AllowedQueries);
    Canonicalize(m_AllowedIntents);
    m_Policy = p;
    m_Policy.Modules = {};
    m_Policy.Queries = {};
    m_Policy.Intents = {};
    return true;
}

bool Runtime::CheckPolicy()
{
    const auto& p = m_Policy;
    const auto& l = p.Limits;
    const bool verified = p.Load >= ScriptLoadPolicy::VerifiedBytecodeOnly;
    if ((p.AuthorizeIntent && (m_Config.DeterministicExecution || p.ExternalLockstep)) ||
        (verified && (!p.ValidateScript || (m_Config.ReadScript && !m_Config.ReadScriptEx))) ||
        (m_Config.BytecodeOnly && p.Load == ScriptLoadPolicy::SourceOnly) ||
        ((m_Config.DeterministicExecution || p.ExternalLockstep) && (p.CheckModule || p.ValidateScript) && !p.RulesHash))
        return false;
    if (p.Load == ScriptLoadPolicy::VerifiedBytecodeOnly)
        m_Config.BytecodeOnly = true;
    if (l.MaxExecutionSafepoints)
        m_Config.EnableNativeCodegen = false;

    Fingerprint hash;
    hash.Number(1);
    hash.Number(static_cast<unsigned>(p.Load));
    hash.Number(p.RulesHash);
    hash.Number(p.ExternalLockstep);
    hash.Number(m_Config.BytecodeOnly);
    hash.Number(p.RestrictModules);
    hash.Names(m_AllowedModules);
    hash.Number(p.RestrictQueries);
    hash.Names(m_AllowedQueries);
    hash.Number(p.RestrictIntents);
    hash.Number(m_AllowedIntents.size());
    for (auto intent : m_AllowedIntents)
        hash.Number(intent);
    const std::uint64_t limits[] = {l.MaxExecutionSafepoints, l.MaxModuleBytes, l.MaxLoadedModules, l.MaxRequireDepth,
        l.MaxEntities, l.MaxQueriesPerStep, l.MaxOutboundMessagesPerStep, l.MaxInboundMessagesPerStep, l.MaxInternedNames};
    const RuntimeConfig defaults;
    bool active = m_Config.MaxBufferBytes != defaults.MaxBufferBytes || m_Config.MaxVMMemoryMB != defaults.MaxVMMemoryMB ||
        m_Config.MaxDeterministicInstructions || m_Config.BytecodeOnly || p.Load != ScriptLoadPolicy::Legacy || p.RulesHash || p.RestrictModules ||
        p.RestrictQueries || p.RestrictIntents || p.ExternalLockstep || p.CheckModule || p.ValidateScript;
    for (auto value : limits)
    {
        hash.Number(value);
        active |= value != 0;
    }
    hash.Number(m_Config.MaxDeterministicInstructions);
    hash.Number(m_Config.MaxBufferBytes);
    hash.Number(m_Config.MaxVMMemoryMB);
    const auto& queues = m_Config.QueueConfig;
    if (queues != RuntimeQueueConfig{})
    {
        active = true;
        hash.Number(0x5155455545530001ull); // Queues v1. Preserve all legacy hashes for defaults.
        hash.Number(queues.ControlCapacity);
        hash.Number(queues.EnableWorkerStaging);
        hash.Number(queues.EnableWorkerStaging ? queues.StagingShardCount : 0);
        hash.Number(queues.EnableWorkerStaging ? queues.StagingRecordsPerShard : 0);
    }
    m_PolicyHash = active ? hash.Value : 0;
    return Account(Resource::Names, m_Names->Count(), l.MaxInternedNames);
}

bool Runtime::Account(Resource resource, std::uint64_t value, std::uint64_t limit)
{
    auto& usage = Usage(resource);
    if (limit && value > limit)
    {
        m_LastLimit = resource;
        m_LastLimitValue = value;
        if (resource == Resource::LoadedModules || resource == Resource::ModuleBytes ||
            resource == Resource::RequireDepth || resource == Resource::Names)
            FailLoadBudget(resource, value);
        if (!usage.Rejections++)
            usage.FirstFrame = m_FrameIndex;
        return false;
    }
    usage.Current = value;
    usage.Peak = (std::max)(value, usage.Peak);
    return true;
}

NameId Runtime::InternLimited(NameTable& names, std::string_view name)
{
    const auto limit = m_Policy.Limits.MaxInternedNames;
    if (limit && names.Count() >= limit && !names.Find(name))
    {
        Account(Resource::Names, names.Count() + 1, limit);
        return 0;
    }
    const auto id = names.Intern(name);
    Account(Resource::Names, names.Count(), 0);
    return id;
}

bool Runtime::PermitModule(const std::string& path, std::string_view importer, bool entry)
{
    if (m_Policy.RestrictModules && !std::any_of(m_AllowedModules.begin(), m_AllowedModules.end(),
        [&](const std::string& rule) { return path == rule || (rule.ends_with('/') && path.starts_with(rule)); }))
    {
        ++m_Resources.ModuleDenials;
        return false;
    }
    if (!m_Policy.CheckModule)
        return true;
    const CallbackScope callback;
    m_InPolicy = true;
    const auto result = m_Policy.CheckModule(m_Policy.UserData, {importer.empty() ? "" : importer.data(),
        path.c_str(), entry, m_Reload != nullptr});
    m_InPolicy = false;
    if (result != 1)
        ++m_Resources.ModuleDenials;
    if (result < 0)
        FailPolicyCallback("Module policy callback failed");
    return result == 1;
}

bool Runtime::PermitScript(const std::string& path, const std::uint8_t* data, std::size_t size, bool bytecode)
{
    if (!m_Policy.ValidateScript)
        return true;
    const CallbackScope callback;
    m_InPolicy = true;
    const auto result = m_Policy.ValidateScript(m_Policy.UserData, {path.c_str(), data, size, bytecode, m_Reload != nullptr});
    m_InPolicy = false;
    if (result != 1)
        ++m_Resources.ScriptDenials;
    if (result < 0)
        FailPolicyCallback("Script validator failed");
    return result == 1;
}

bool Runtime::PermitIntent(const MessageView& message, Handle subject, bool async)
{
    if (message.MessageId == gen::Core::Id::CancelAction)
        return true;
    if (m_Policy.RestrictIntents &&
        !std::binary_search(m_AllowedIntents.begin(), m_AllowedIntents.end(), message.MessageId))
        return false;
    if (!m_Policy.AuthorizeIntent)
        return true;
    const auto* meta = m_Schema.FindMessageMeta(message.MessageId);
    const auto* payload = message.Payload;
    if (meta->VisitHandles)
    {
        if (!ResolvePayload(message, m_DispatchPayload.get()))
            return false;
        payload = m_DispatchPayload.get();
    }
    const CallbackScope callback;
    m_InPolicy = true;
    const auto result = m_Policy.AuthorizeIntent(m_Policy.UserData, {m_RuntimeId, m_FrameIndex, message.MessageId,
        subject, payload, message.PayloadSize, async});
    m_InPolicy = false;
    if (result < 0)
    {
        m_FaultInfo.EntityId = subject.GetEntityId();
        Fault("Intent authorization callback failed", FaultKind::Policy);
    }
    return result == 1;
}

// The VM has yielded. No observer has borrowed the buffer yet. Compact bytes and
// ticket indices together only when a rejection actually occurred.
void Runtime::CompactDenied()
{
    auto& storage = m_Outbound->Storage();
    auto* bytes = storage.Data();
    auto header = ReadUnaligned<FrameHeader>(bytes);
    std::uint32_t kept = 0;
    std::uint32_t cursor = sizeof(FrameHeader);
    for (std::uint32_t i = 0; i < m_TicketCount; ++i)
    {
        const auto& entry = m_Tickets[i];
        const auto end = i + 1 == m_TicketCount ? static_cast<std::uint32_t>(storage.Size()) : m_Tickets[i+1].MessageOffset;
        if (entry.Denied || (entry.Status != LF_TICKET_OK && entry.Status != LF_TICKET_NO_TICKET_VALID))
        {
            if (entry.Denied) ++m_Resources.IntentDenials;
            if (entry.Status == LF_TICKET_OK)
            {
                const auto producer = m_DeterministicSim ?
                    ProducerKey::Make(ProducerDomain::DeterministicSimEntity, entry.Target.GetEntityId(), 1) : ProducerKey{};
                if (SubmitActionDone(entry.Ticket, gen::Core::ActionResult::Failed, producer) != BufferStatus::Ok)
                {
                    Fault("Could not deliver intent rejection");
                    return;
                }
            }
            continue;
        }
        const auto size = end - entry.MessageOffset;
        if (cursor != entry.MessageOffset)
            std::memmove(bytes + cursor, bytes + entry.MessageOffset, size);
        m_Tickets[kept] = entry;
        m_Tickets[kept++].MessageOffset = cursor;
        cursor += size;
    }
    m_TicketCount = header.MessageCount = kept;
    header.PayloadBytes = cursor - static_cast<std::uint32_t>(sizeof(header));
    std::memcpy(bytes, &header, sizeof(header));
    if (m_Outbound->Validate(cursor, kept, m_Schema) != BufferStatus::Ok)
        Fault("Filtered outbound frame failed validation");
}
}

// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/runtime.hpp"
#include "luauflow/replay.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>
#include <new>
#include <utility>

namespace lf
{
namespace
{
namespace Core = gen::Core;
constexpr std::uint32_t MinBufferBytes = sizeof(FrameHeader) + sizeof(MessageHeader) + Core::EntitySpawned::WireSize;
constexpr bool IsDebugMessage(std::uint16_t id) { return id >= 0x00F0 && id <= 0x00FF; }
bool IsRngStateValid(const det::RngState& state)
{
    return std::any_of(state.begin(), state.end(), [](auto word) { return word != 0; });
}
std::atomic<std::uint64_t> NextRuntimeId{1};
}

Runtime::Runtime() : m_Owner(std::this_thread::get_id()), m_Names(std::make_unique<NameTable>())
{
    m_Roots.emplace("luauflow", "Scripts/LuauFlow");
    m_Roots.emplace("luauflow-gen", "Scripts/Generated");
}

Runtime::~Runtime() { Close(); }

bool Runtime::IsOwner() const { return std::this_thread::get_id() == m_Owner && !m_InPolicy; }

bool Runtime::IsCurrent(RuntimeEntityRef ref) const
{
    return IsOwner() && m_State == RuntimeState::Running && ref.RuntimeId && m_RuntimeId == ref.RuntimeId &&
        m_Handles.IsValidExact(ref.Entity);
}

bool Runtime::CanRegister() const
{
    return IsOwner() && !s_CallbackDepth && m_Phase == FramePhase::Idle &&
        (m_State == RuntimeState::Uninitialized || m_State == RuntimeState::Faulted);
}

std::uint64_t Runtime::AllocateRuntimeId()
{
    return NextRuntimeId.fetch_add(1, std::memory_order_relaxed);
}

bool Runtime::CanWrite() const
{
    return IsOwner() && m_State == RuntimeState::Running && m_Phase != FramePhase::Ending;
}

SchemaRegistry& Runtime::GetSchemaRegistry() { return m_Schema; }
const HandleRegistry& Runtime::GetHandleRegistry() const { return m_Handles; }
const NameTable& Runtime::GetNameTable() const { return *m_Names; }
InboundStaging& Runtime::GetInboundStaging() { return *m_Staging; }
RuntimeState Runtime::GetState() const { return m_State; }
std::uint64_t Runtime::GetRuntimeId() const { return m_RuntimeId; }
std::uint64_t Runtime::GetLastFrameHash() const { return m_LastFrameHash; }
const RuntimeStats& Runtime::GetStats() const { return m_Stats; }
const ModuleLoadTimings& Runtime::GetBootTimings() const { return m_BootTimings; }
const ModuleLoadTimings& Runtime::GetHotReloadTimings() const { return m_HotReloadTimings; }

bool Runtime::GetFrameHash(std::uint32_t frameIndex, std::uint64_t& outHash) const
{
    if (!IsOwner())
        return false;
    for (std::size_t age = 1; age <= m_FrameHashCount; ++age)
    {
        const auto& entry = m_FrameHashes[(m_FrameHashNext + m_FrameHashes.size() - age) % m_FrameHashes.size()];
        if (entry.Index == frameIndex)
        {
            outHash = entry.Hash;
            return true;
        }
    }
    return false;
}

bool Runtime::GetGlobalRngState(det::RngState& outState) const
{
    if (!IsOwner() || !m_Config.DeterministicExecution || m_State != RuntimeState::Running)
        return false;
    outState = m_MatchRng.State;
    return true;
}

bool Runtime::SetGlobalRngState(const det::RngState& state)
{
    if (!IsOwner() || m_Phase != FramePhase::Idle || !m_Config.DeterministicExecution ||
        m_State != RuntimeState::Running || !IsRngStateValid(state))
        return false;
    m_MatchRng.State = state;
    return true;
}

bool Runtime::GetEntityRngState(std::uint64_t entityId, det::RngState& outState) const
{
    if (!IsOwner() || m_State != RuntimeState::Running)
        return false;
    const auto found = m_EntityRngs.find(entityId);
    if (found == m_EntityRngs.end())
        return false;
    outState = found->second.State;
    return true;
}

bool Runtime::SetEntityRngState(std::uint64_t entityId, const det::RngState& state)
{
    if (!IsOwner() || m_Phase != FramePhase::Idle || m_State != RuntimeState::Running || !IsRngStateValid(state))
        return false;
    const auto found = m_EntityRngs.find(entityId);
    if (found == m_EntityRngs.end())
        return false;
    found->second.State = state;
    return true;
}

std::vector<std::uint64_t> Runtime::GetEntityRngIds() const
{
    std::vector<std::uint64_t> ids;
    if (IsOwner() && m_State == RuntimeState::Running)
    {
        ids.reserve(m_EntityRngs.size());
        for (const auto& entry : m_EntityRngs)
            ids.push_back(entry.first);
    }
    return ids;
}

det::CoreDeterministicSim* Runtime::GetDeterministicSim()
{
    return IsOwner() ? m_DeterministicSim.get() : nullptr;
}

const det::CoreDeterministicSim* Runtime::GetDeterministicSim() const
{
    return IsOwner() ? m_DeterministicSim.get() : nullptr;
}

bool Runtime::RegisterScriptRoot(std::string_view alias, std::string_view baseDir)
{
    if (alias.starts_with('@'))
        alias.remove_prefix(1);
    if (!CanRegister() || alias.empty() ||
        alias.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string_view::npos ||
        baseDir.empty() || baseDir.find('\0') != std::string_view::npos)
        return false;
    m_Roots.insert_or_assign(std::string(alias), baseDir);
    return true;
}

bool Runtime::RegisterHostDispatcher(HostType type, IBufferDispatcher* dispatcher)
{
    if (!CanRegister() || type == HostType::Invalid || !dispatcher)
        return false;
    auto& slot = m_HostDispatchers[static_cast<std::uint8_t>(type)];
    if (slot)
        return false;
    slot = dispatcher;
    return true;
}

bool Runtime::RegisterRangeDispatcher(std::uint16_t minId, std::uint16_t maxId, IBufferDispatcher* dispatcher)
{
    if (!CanRegister() || !dispatcher || minId > maxId)
        return false;
    const auto position = std::lower_bound(m_RangeDispatchers.begin(), m_RangeDispatchers.end(), minId,
        [](const Range& range, std::uint16_t id) { return range.Last < id; });
    if (position != m_RangeDispatchers.end() && position->First <= maxId)
        return false;
    m_RangeDispatchers.insert(position, {minId, maxId, dispatcher});
    return true;
}

bool Runtime::RegisterDebugDispatcher(IBufferDispatcher* dispatcher)
{
    if (!CanRegister() || !dispatcher || m_DebugDispatcher)
        return false;
    m_DebugDispatcher = dispatcher;
    return true;
}

bool Runtime::RegisterQueryProvider(IQueryProvider* provider)
{
    if (!CanRegister() || !provider)
        return false;
    std::size_t count = 0;
    const auto* functions = provider->GetFunctions(count);
    if (count == 0)
        return true;
    if (!functions)
        return false;
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto& query = functions[i];
        if (!query.Name || !*query.Name || !query.Signature || !query.Function)
            return false;
        const auto hasName = [&query](const NativeFnMeta& entry) { return std::strcmp(query.Name, entry.Name) == 0; };
        if (std::any_of(m_Queries.begin(), m_Queries.end(), hasName) ||
            std::any_of(functions, functions + i, hasName))
            return false;
    }
    m_Queries.reserve(m_Queries.size() + count);
    for (std::size_t i = 0; i < count; ++i)
        m_Queries.push_back(functions[i]);
    return true;
}

bool Runtime::RegisterDeterministicScriptValidator(DeterministicScriptValidatorFn validator, void* userData)
{
    if (!CanRegister() || !validator)
        return false;
    m_ValidateDeterministicScript = validator;
    m_ScriptValidatorData = userData;
    return true;
}

bool Runtime::RegisterDeterministicManifest(std::string_view manifestText)
{
    if (!CanRegister())
        return false;
    std::string error;
    if (!m_DeterministicManifest.Parse(manifestText, error))
    {
        Log(LogLevel::Error, error.c_str());
        return false;
    }
    m_ManifestInjected = true;
    return true;
}

void Runtime::Log(LogLevel level, const char* message) const
{
    if (m_Config.Log)
    {
        const CallbackScope callback;
        m_Config.Log(m_Config.UserData, level, message);
    }
    else
        std::fprintf(stderr, "LuauFlow: %s\n", message);
}

void Runtime::Fault(const char* message, FaultKind kind, Resource limit)
{
    if (m_FaultInfo.Kind == FaultKind::None)
    {
        auto& info = m_FaultInfo;
        info.Kind = kind;
        info.RuntimeId = m_RuntimeId;
        info.FrameIndex = m_FrameIndex;
        info.Phase = m_State == RuntimeState::Booting ? FaultPhase::Boot : m_Reload ? FaultPhase::Reload :
            m_Phase == FramePhase::Preparing ? FaultPhase::Step : m_Phase == FramePhase::Ending ? FaultPhase::EndStep :
            m_Phase == FramePhase::Idle ? FaultPhase::Idle : FaultPhase::Dispatch;
        info.Limit = limit;
        info.Usage = limit == Resource::None ? 0 :
            limit == m_LastLimit ? m_LastLimitValue : Usage(limit).Current;
        if (m_ExecutingModule)
            std::snprintf(info.Module, sizeof(info.Module), "%s", m_ExecutingModule->Path.c_str());
        std::snprintf(info.Text, sizeof(info.Text), "%s", message);
    }
    ClearDebugPause();
    m_GCPressure = {};
    m_State = RuntimeState::Faulted;
    Log(LogLevel::Error, message);
}

void Runtime::RecordVmLimit()
{
    if (m_RejectedVmBytes)
    {
        m_LastLimit = Resource::VMBytes;
        m_LastLimitValue = m_RejectedVmBytes;
    }
}

void Runtime::RecordBufferFailure(BufferStatus status, const char* message, bool fatal)
{
    if (status == BufferStatus::Overflow)
        ++m_Stats.OverflowCount;
    if (fatal)
    {
        char diagnostic[256];
        std::snprintf(diagnostic, sizeof(diagnostic), "%s (BufferStatus %u)", message, unsigned(status));
        if (status == BufferStatus::OutOfMemory && m_Phase == FramePhase::Preparing && m_RejectedVmBytes)
        {
            RecordVmLimit();
            Fault(diagnostic, FaultKind::ResourceLimit, Resource::VMBytes);
        }
        else
            Fault(diagnostic);
    }
}

bool Runtime::Boot(const RuntimeConfig& config)
{
    if (!CanRegister())
        return false;

    // The configuration may refer to the entry name retained by this instance.
    {
        const std::string entry = config.EntryModule ? config.EntryModule : "";
        const RuntimeConfig nextConfig = config;
        Close();
        m_Config = nextConfig;
        m_EntryModule = entry;
        m_Config.EntryModule = m_EntryModule.c_str();
    }
    m_State = RuntimeState::Booting;
    m_RuntimeId = std::exchange(m_PendingNumericRuntimeId, 0);
    if (!m_RuntimeId)
        m_RuntimeId = AllocateRuntimeId();
    m_Stats = {};
    m_Resources = {};
    m_LastLimit = Resource::None;
    m_LastLimitValue = 0;
    m_RejectedVmBytes = 0;
    m_FaultInfo = {};
    m_NextInboundCount = 0;
    m_PolicyHash = 0;
    if (!CheckPolicy())
    {
        Fault("Invalid runtime policy", FaultKind::Policy);
        return false;
    }
    const CallbackScope bootScope;
    m_BootTimings = {};
    m_HotReloadTimings = {};
    m_FirstStepPending = true;

    if (m_Config.EnableNumericEval && (m_Config.DeterministicExecution ||
        !m_Config.NumericFormulaSafepointBudget || !m_Config.MaxNumericFormulaSourceBytes))
    {
        Fault("Numeric formula evaluation requires non-deterministic execution and positive limits");
        return false;
    }

    if (m_Config.DeterministicExecution && m_Config.BytecodeOnly && m_ValidateDeterministicScript)
    {
        Fault("Deterministic BytecodeOnly boot cannot run the registered script validator without source");
        return false;
    }

    if (!m_Config.PerformanceConfig.IsValid())
    {
        Fault("Invalid GC mode or WatchdogClockInterval");
        return false;
    }
    const auto& queues = m_Config.QueueConfig;
    if (!queues.IsValid())
    {
        Fault("Invalid control or worker queue capacity");
        return false;
    }
    const auto schemaStatus = m_Schema.Finalize(m_Config.DeterministicExecution);
    // Luau 0.750 caps buffer objects at 1 GiB.
    if (schemaStatus != SchemaStatus::Ok || m_EntryModule.empty() ||
        (m_Config.EnableCoreDeterministicSim && !m_Config.DeterministicExecution) ||
        m_Config.MaxBufferBytes < MinBufferBytes || m_Config.MaxBufferBytes > (1u << 30))
    {
        char diagnostic[160];
        std::snprintf(diagnostic, sizeof(diagnostic), "Invalid boot configuration (SchemaStatus %u)", unsigned(schemaStatus));
        Fault(diagnostic);
        return false;
    }
    if (m_Config.DeterministicExecution)
    {
        if (!LoadDeterministicManifest())
        {
            Fault("Could not load the deterministic bytecode manifest");
            return false;
        }
        m_MatchRng.Seed(m_Config.MatchSeed);
    }
    if (m_Config.EnableCoreDeterministicSim)
    {
        m_DeterministicSim.reset(new (std::nothrow) det::CoreDeterministicSim(*this));
        if (!m_DeterministicSim)
        {
            Fault("Could not allocate deterministic simulator");
            return false;
        }
    }

    if (const auto size = m_Schema.GetMaxHandlePayloadSize(); size != 0)
    {
        m_DispatchPayload.reset(new (std::nothrow) std::uint8_t[size]);
        if (!m_DispatchPayload)
        {
            Fault("Could not allocate outbound handle resolution storage");
            return false;
        }
    }

    const auto inboundBytes = std::clamp(m_Config.InitialInboundBytes, std::uint32_t{sizeof(FrameHeader)}, m_Config.MaxBufferBytes);
    const auto outboundBytes = std::clamp(m_Config.InitialOutboundBytes, std::uint32_t{sizeof(FrameHeader)}, m_Config.MaxBufferBytes);
    m_Inbound.reset(new (std::nothrow) InboundBuffer(m_Schema, m_Handles, m_RuntimeId,
        m_Config.MaxBufferBytes, queues.ControlCapacity, m_Config.DeterministicExecution, inboundBytes,
        m_Config.InboundAllocation));
    if (!m_Inbound || !m_Inbound->IsControlQueueReady())
    {
        Close();
        Fault("Could not allocate pending inbound control queue");
        return false;
    }
    m_Outbound.reset(new (std::nothrow) OutboundBuffer(outboundBytes, m_Config.MaxBufferBytes));
    // Keep a valid staging reference for ObjectOnly runtimes. No worker can publish to zero shards.
    m_Staging.reset(new (std::nothrow) InboundStaging(queues.EnableWorkerStaging ? queues.StagingShardCount : 0,
        queues.EnableWorkerStaging ? queues.StagingRecordsPerShard : 0, {}, &m_Schema));
    if (!m_Outbound || !m_Staging ||
        m_Inbound->FrontStorage().Capacity() != inboundBytes || m_Outbound->Storage().Capacity() != outboundBytes ||
        m_Staging->Drain(nullptr, nullptr, nullptr) != BufferStatus::Ok)
    {
        Close();
        Fault("Runtime boot failed", m_LastLimit != Resource::None ? FaultKind::ResourceLimit : FaultKind::Script, m_LastLimit);
        return false;
    }
    auto previousNames = CopyNamesForBoot();
    m_Names.swap(previousNames);
    if (!BootVm() || m_State == RuntimeState::Faulted)
    {
        Fault("Runtime boot failed", m_LastLimit != Resource::None ? FaultKind::ResourceLimit : FaultKind::Script, m_LastLimit);
        Close();
        m_Names.swap(previousNames);
        return false;
    }
    if (m_Config.DeterministicExecution)
        m_Names->Freeze();
    if (m_Config.ActionCatalog)
        m_Config.ActionCatalog->Freeze();
    m_State = RuntimeState::Running;
    ResetGCBaseline();
    return true;
}

void Runtime::Close()
{
    ReleaseStep();
    m_DeterministicSim.reset();
    m_PendingRngDespawns = 0;
    m_Inbound.reset();
    m_Outbound.reset();
    CloseVm();
    m_Staging.reset();
    m_DispatchPayload.reset();
    m_Handles = HandleRegistry{};
    m_Tickets.reset();
    m_TicketCapacity = 0;
    m_TicketCount = 0;
    m_Phase = FramePhase::Idle;
    m_HasFrame = false;
    m_Dispatched = false;
    m_ControlSequence = 0;
    m_LastFrameHash = 0;
    m_FrameHashNext = 0;
    m_FrameHashCount = 0;
    m_FrameIndex = 0;
    m_LogicalTime = 0;
    m_EntityRngs.clear();
    m_DeterministicInterrupts = 0;
    m_DeterministicBudgetExceeded = false;
    m_DeterministicDtMs = 0;
}

void Runtime::Shutdown()
{
    if (!IsOwner() || s_CallbackDepth || m_InNumericEval || m_State == RuntimeState::Booting ||
        (m_Phase != FramePhase::Idle && m_State != RuntimeState::DebugPaused))
        return;
    Close();
    m_Config.Trace = nullptr;
    m_NumericFormulas.clear();
    m_NumericFormulaModules.clear();
    m_PendingNumericRuntimeId = 0;
    m_RuntimeId = 0;
    m_State = RuntimeState::Uninitialized;
}

bool Runtime::Reboot()
{
    if (!IsOwner() || s_CallbackDepth || m_InNumericEval || m_EntryModule.empty() || m_State == RuntimeState::Booting ||
        (m_Phase != FramePhase::Idle && m_State != RuntimeState::DebugPaused))
        return false;
    auto* const trace = m_Config.Trace;
    Shutdown();
    m_Config.Trace = trace;
    return Boot(m_Config);
}

NameId Runtime::InternName(std::string_view name)
{
    if (!IsOwner())
        return 0;
    return m_Reload ? m_Names->Find(name) : InternLimited(*m_Names, name);
}

std::unique_ptr<NameTable> Runtime::CopyNamesForBoot() const
{
    auto names = std::make_unique<NameTable>();
    for (NameId id = 1; id != 0; ++id)
    {
        const auto name = m_Names->GetName(id);
        if (name.empty())
            break;
        names->Intern(name);
    }
    return names;
}

ProducerKey Runtime::NextControlProducer()
{
    // Each control gets its own deterministic lifecycle source in FIFO order.
    return ProducerKey::Make(ProducerDomain::SystemLifecycle, ++m_ControlSequence, 1);
}

Handle Runtime::CreateEntity(HostType type, NameId script, std::uint32_t spawnFlags,
    std::uint64_t hostUserData, std::uint32_t seed)
{
    if (!CanWrite() || script == 0 || m_Names->GetName(script).empty())
        return {};
    auto& entities = Usage(Resource::Entities);
    const auto limit = m_Policy.Limits.MaxEntities;
    if (limit && entities.Current >= limit)
    {
        Account(Resource::Entities, entities.Current + 1, limit);
        return {};
    }
    const auto handle = m_Handles.Allocate(type, hostUserData, script);
    if (handle.IsZero())
        return {};
    const auto status = m_Inbound->QueueSpawn(handle, {script, spawnFlags, seed, 1}, NextControlProducer());
    if (status == BufferStatus::Ok)
    {
        Account(Resource::Entities, entities.Current + 1, 0);
        if (m_Config.DeterministicExecution)
            m_EntityRngs.try_emplace(handle.GetEntityId(), seed);
        if (m_DeterministicSim)
            m_DeterministicSim->m_Entities.try_emplace(handle.GetEntityId());
        return handle;
    }
    m_Handles.Destroy(handle);
    RecordBufferFailure(status, "Could not queue EntitySpawned", true);
    return {};
}

bool Runtime::CanDestroyEntity(Handle handle) const
{
    return CanWrite() && m_Handles.IsValidExact(handle);
}

bool Runtime::DestroyEntity(Handle handle, std::uint8_t reason)
{
    if (!CanDestroyEntity(handle))
        return false;
    const auto status = m_Inbound->QueueDespawn(handle, {reason}, NextControlProducer());
    if (status == BufferStatus::Ok)
    {
        if (m_Config.DeterministicExecution)
            ++m_PendingRngDespawns;
        if (m_DeterministicSim)
            m_DeterministicSim->m_Entities.erase(handle.GetEntityId());
        const bool destroyed = m_Handles.Destroy(handle);
        if (destroyed && Usage(Resource::Entities).Current)
            --Usage(Resource::Entities).Current;
        return destroyed;
    }
    RecordBufferFailure(status, "Could not queue EntityDespawned", true);
    return false;
}

std::uint32_t Runtime::GetActiveActionToken(Handle handle) const
{
    if (!IsOwner() || m_State != RuntimeState::Running)
        return 0;
    const auto* slot = m_Handles.FindInFlight(handle);
    return slot && !slot->bTerminalDeliveredToLuau && !slot->bCancelledByScript ? slot->ActiveToken : 0;
}

bool Runtime::HasHostActionToContinue(Handle handle) const
{
    if (!GetActiveActionToken(handle) || m_DeterministicSim)
        return false;
    const auto* slot = m_Handles.FindInFlight(handle);
    if (slot->bCompleted || slot->ActiveHandle != handle ||
        slot->ActiveEpoch != m_Handles.ResolveById(handle.GetEntityId()).HostEpoch)
        return false;
    for (std::uint32_t i = 0; i < m_TicketCount; ++i)
    {
        const auto& entry = m_Tickets[i];
        if (entry.Status == LF_TICKET_OK && !entry.HandedOff && entry.Ticket.Handle == handle &&
            entry.Ticket.StartEpoch == slot->ActiveEpoch && entry.Ticket.Token == slot->ActiveToken)
            return false;
    }
    return true;
}

bool Runtime::DrainStagingForMigration()
{
    if (!CanWrite())
        return false;
    const auto status = DrainStaging();
    if (status != BufferStatus::Ok && m_State != RuntimeState::Faulted)
        RecordBufferFailure(status, "Could not drain staged inputs before Rebind", false);
    return status == BufferStatus::Ok && m_State == RuntimeState::Running;
}

void Runtime::FaultExternal(const char* reason)
{
    if (IsOwner() && !m_InNumericEval && (m_State == RuntimeState::Running || m_State == RuntimeState::DebugPaused))
    {
        if (m_State == RuntimeState::DebugPaused && m_Phase == FramePhase::Preparing)
            DiscardFrame();
        Fault(reason ? reason : "External host fault", FaultKind::External);
    }
}

bool Runtime::Rebind(Handle handle, HostType newHost, std::uint64_t newUserData,
    Core::MigrationHandoffPolicy policy, Handle& outNewHandle, std::uint16_t& outNewEpoch,
    ActionTicket& outNewTicket, bool& outIssuedNewTicket)
{
    outNewHandle = {};
    outNewEpoch = 0;
    outNewTicket = {};
    outIssuedNewTicket = false;
    if (!CanWrite() || (m_Policy.AuthorizeIntent && m_Phase != FramePhase::Idle) ||
        !m_Handles.IsValidExact(handle) || newHost == HostType::Invalid ||
        policy > Core::MigrationHandoffPolicy::Reemit)
        return false;
    if (!DrainStagingForMigration())
        return false;
    const auto previousEpoch = m_Handles.ResolveById(handle.GetEntityId()).HostEpoch;
    const auto* slot = m_Handles.FindInFlight(handle);
    const auto activeToken = slot->ActiveToken;
    // The original executor must see its cancel before another host can take
    // ownership, even if a later command has already replaced the active slot.
    for (std::uint32_t i = 0; i < m_TicketCount; ++i)
        if (m_Tickets[i].PendingHostCancel && m_Tickets[i].Target == handle)
            return false;
    if (!m_DeterministicSim && policy == Core::MigrationHandoffPolicy::ContinueExisting &&
        activeToken != 0 && !slot->bCompleted && !slot->bCancelledByScript &&
        slot->ActiveHandle == handle && !HasHostActionToContinue(handle))
    {
        // BeginStep reserved the ticket but has yet to deliver the command.
        policy = Core::MigrationHandoffPolicy::Reemit;
    }
    MigrationResult migration;
    const auto status = m_Inbound->Rebind(handle, newHost, newUserData, policy, migration, NextControlProducer());
    if (status != BufferStatus::Ok)
    {
        RecordBufferFailure(status, "Could not queue HostMigrated", true);
        return false;
    }
    outNewHandle = migration.NewHandle;
    outNewEpoch = migration.NewEpoch;
    outNewTicket = migration.ReplacementTicket;
    outIssuedNewTicket = outNewTicket.Token != 0;
    if (m_DeterministicSim)
    {
        auto& action = m_DeterministicSim->m_Entities.find(handle.GetEntityId())->second.Active;
        if (outIssuedNewTicket && action.Ticket.Token == outNewTicket.Token)
            action.Ticket = outNewTicket;
        else
            action = {};
        // The replacement credential stays with the simulation authority.
        outNewTicket = {};
        outIssuedNewTicket = false;
    }
    if (m_ActiveDispatchTicket && m_ActiveDispatchTicket->Handle == handle &&
        m_ActiveDispatchTicket->StartEpoch == previousEpoch && m_ActiveDispatchTicket->Token == activeToken)
        *m_ActiveDispatchTicket = outNewTicket;
    return true;
}

BufferStatus Runtime::WriteInboundRaw(std::uint16_t msgId, Handle target, const void* payload,
    std::uint16_t size, ProducerKey producer)
{
    if (msgId == Core::Id::ActionDone)
        return BufferStatus::ForbiddenMessage;
    if (!CanWrite())
        return BufferStatus::Busy;
    const auto limit = m_Policy.Limits.MaxInboundMessagesPerStep;
    if (limit && m_NextInboundCount >= limit)
    {
        Account(Resource::Inbound, m_NextInboundCount + 1, limit);
        return BufferStatus::InvalidCapacity;
    }
    const auto status = m_Inbound->WriteRaw(msgId, target, {static_cast<const std::uint8_t*>(payload), size}, producer);
    if (status == BufferStatus::Ok)
    {
        Account(Resource::Inbound, ++m_NextInboundCount, 0);
        return status;
    }
    const bool fatal = m_Config.DeterministicExecution &&
        (status == BufferStatus::Overflow || status == BufferStatus::OutOfMemory);
    RecordBufferFailure(status, "Deterministic inbound event exceeds input capacity", fatal);
    return status;
}

BufferStatus Runtime::SubmitActionDone(const ActionTicket& ticket, Core::ActionResult result)
{
    if (!IsOwner())
        return BufferStatus::Busy;
    if (m_DeterministicSim)
        return BufferStatus::ForbiddenMessage;
    return SubmitActionDone(ticket, result, {});
}

BufferStatus Runtime::SubmitActionDone(const ActionTicket& ticket, Core::ActionResult result, ProducerKey producer)
{
    if (!CanWrite())
        return BufferStatus::Busy;
    if (result > Core::ActionResult::Interrupted)
        return BufferStatus::InvalidArgument;
    if (producer.LocalSeq == 0)
        producer = NextControlProducer();
    const auto status = m_Inbound->SubmitActionDone(ticket, result, producer);
    if (status == BufferStatus::InvalidTicket)
        ++m_Stats.GhostDrops;
    else if (status != BufferStatus::Ok && status != BufferStatus::InvalidProducerKey)
        RecordBufferFailure(status, "Could not queue authoritative ActionDone", true);
    return status;
}

BufferStatus Runtime::DrainStaging()
{
    const auto quota = m_Policy.Limits.MaxInboundMessagesPerStep;
    const std::size_t remaining = m_Config.DeterministicExecution && quota ?
        (m_NextInboundCount < quota ? quota - m_NextInboundCount : 0u) : SIZE_MAX;
    return m_Staging->DrainBounded(this,
        [](void* context, MessageView message, ProducerKey producer) {
            auto& runtime = *static_cast<Runtime*>(context);
            if (runtime.m_State != RuntimeState::Running)
                return BufferStatus::Busy;
            const auto limit = runtime.m_Policy.Limits.MaxInboundMessagesPerStep;
            if (limit && runtime.m_NextInboundCount >= limit)
            {
                runtime.Account(Resource::Inbound, runtime.m_NextInboundCount + 1, limit);
                return BufferStatus::InvalidCapacity;
            }
            const auto status = runtime.m_Inbound->WriteRaw(message.MessageId, message.Target,
                {message.Payload, message.PayloadSize}, producer);
            if (status == BufferStatus::Ok)
                runtime.Account(Resource::Inbound, ++runtime.m_NextInboundCount, 0);
            if (status != BufferStatus::Overflow)
                return status;
            const auto producerStatus = runtime.m_Inbound->ValidateInput(0, producer);
            if (producerStatus != BufferStatus::Ok)
                return producerStatus;
            const auto* meta = runtime.m_Schema.FindMessageMeta(message.MessageId);
            if (!meta || !meta->AcceptsPayload(message.Payload, message.PayloadSize))
                return BufferStatus::InvalidSchema;
            // A single schema-valid event can permanently exceed the world's configured frame capacity.
            runtime.RecordBufferFailure(status, "Deterministic inbound event exceeds input capacity",
                runtime.m_Config.DeterministicExecution);
            return BufferStatus::InvalidCapacity;
        },
        [](void* context, ReceiptCandidate candidate) {
            auto& runtime = *static_cast<Runtime*>(context);
            if (runtime.m_DeterministicSim)
                return BufferStatus::Ok; // Local worker completions have no authority in this mode.
            if (runtime.m_Config.DeterministicExecution && candidate.Producer.LocalSeq == 0)
                return BufferStatus::InvalidProducerKey;
            const auto status = runtime.SubmitActionDone(candidate.Ticket, candidate.Result, candidate.Producer);
            return status == BufferStatus::InvalidTicket ? BufferStatus::Ok : status;
        },
        [](void* context, BufferStatus status) {
            auto& runtime = *static_cast<Runtime*>(context);
            if (status == BufferStatus::InvalidCapacity && runtime.m_Config.DeterministicExecution &&
                runtime.m_Policy.Limits.MaxInboundMessagesPerStep)
            {
                const auto quota = runtime.m_Policy.Limits.MaxInboundMessagesPerStep;
                runtime.Account(Resource::Inbound, std::uint64_t(quota) + 1, quota);
                return;
            }
            char diagnostic[96];
            std::snprintf(diagnostic, sizeof(diagnostic), "Dropped invalid staged input (BufferStatus %u)",
                unsigned(status));
            runtime.Log(LogLevel::Warning, diagnostic);
        }, remaining);
}

bool Runtime::ResolvePayload(const MessageView& message, std::uint8_t* destination, const MessageMeta* meta) const
{
    if (!meta) meta = m_Schema.FindMessageMeta(message.MessageId);
    if (!meta->VisitHandles)
        return true;
    if (destination)
        std::memcpy(destination, message.Payload, message.PayloadSize);
    struct Resolution
    {
        const HandleRegistry& Handles;
        std::uint8_t* Destination;
        std::uint16_t PayloadSize;
    } resolution{m_Handles, destination, message.PayloadSize};
    return meta->VisitHandles(message.Payload, message.PayloadSize,
        [](std::uint16_t offset, Handle wire, bool required, void* context) noexcept
        {
            const auto& state = *static_cast<Resolution*>(context);
            if (std::size_t{offset} + sizeof(wire) > state.PayloadSize)
                return false;
            const auto id = wire.GetEntityId();
            const auto resolved = state.Handles.ResolveById(id).Handle;
            if ((required || id != 0) && resolved.IsZero())
                return false;
            if (state.Destination)
                std::memcpy(state.Destination + offset, &resolved, sizeof(resolved));
            return true;
        }, &resolution);
}

void Runtime::BuildTickets(std::uint32_t messageCount)
{
    if (messageCount == 0)
    {
        m_TicketCount = 0;
        return;
    }
    if (messageCount > m_TicketCapacity)
    {
        const auto maxCount = static_cast<std::uint32_t>((m_Config.MaxBufferBytes - sizeof(FrameHeader)) /
            sizeof(MessageHeader));
        const auto capacity = std::clamp(m_TicketCapacity * 2, messageCount, maxCount);
        std::unique_ptr<TicketEntry[]> tickets(new (std::nothrow) TicketEntry[capacity]);
        if (!tickets)
        {
            Fault("Could not allocate outbound ticket table");
            return;
        }
        m_Tickets = std::move(tickets);
        m_TicketCapacity = capacity;
    }
    const bool filter = m_Policy.RestrictIntents || m_Policy.AuthorizeIntent;
    bool rejected = false;
    m_TicketCount = messageCount;
    std::size_t offset = sizeof(FrameHeader);
    // Validate already checked every header, payload and the final cursor.
    // This synchronous walk cannot grow or replace the sealed frame.
    const auto* data = m_Outbound->View().Data;
    const MessageMeta* meta = nullptr;
    ResolvedHandle subject{};
    bool issued = false;
    for (std::uint32_t i = 0; i < m_TicketCount; ++i)
    {
        auto& entry = m_Tickets[i];
        entry = {};
        entry.MessageOffset = static_cast<std::uint32_t>(offset);
        const auto head = ReadUnaligned<MessageHeader>(data + offset);
        offset += sizeof(head);
        const MessageView message{head.MessageId, head.PayloadSize, head.GetTarget(), data + offset};
        offset += head.PayloadSize;
        if (!meta || meta->MessageId != message.MessageId)
            meta = m_Schema.FindMessageMeta(message.MessageId);
        // Only reuse a live subject within an unfiltered synchronous run.
        // Payload handles are visited for every row, independently of the subject.
        if (filter || meta->HasAsyncToken || subject.Handle.IsZero() ||
            subject.Handle.GetEntityId() != message.Target.GetEntityId())
            subject = m_Handles.ResolveById(message.Target.GetEntityId());
        entry.Target = subject.Handle;
        const bool allowsZeroTarget = !meta->HasAsyncToken &&
            (meta->Dispatch == DispatchMode::Range || IsDebugMessage(message.MessageId));
        if (entry.Target.IsZero() && (!message.Target.IsZero() || !allowsZeroTarget))
        {
            ++m_Stats.GhostDrops;
            continue;
        }
        if (!meta->HasAsyncToken)
        {
            if (filter && message.MessageId == Core::Id::CancelAction)
            {
                const auto cancel = message.ReadAs<Core::CancelAction>();
                const auto* slot = m_Handles.FindInFlight(entry.Target);
                if (!cancel || !slot || !cancel->Token || slot->ActiveToken != cancel->Token ||
                    slot->bCancelledByScript || slot->bCompleted)
                    continue;
            }
            if (ResolvePayload(message, nullptr, meta))
            {
                if (filter && !PermitIntent(message, entry.Target, false))
                {
                    entry.Denied = rejected = true;
                    if (m_State == RuntimeState::Faulted)
                        return;
                    continue;
                }
                entry.Status = LF_TICKET_NO_TICKET_VALID;
                // Script exit abandons the wait. Still deliver the control to the executor.
                // The built-in simulator consumes controls in order and settles its own ticket.
                if ((!m_DeterministicSim || filter) && message.MessageId == Core::Id::CancelAction)
                {
                    const auto cancel = message.ReadAs<Core::CancelAction>();
                    auto* slot = m_Handles.FindInFlight(entry.Target);
                    if (cancel && slot && !slot->bCompleted && !slot->bCancelledByScript &&
                        slot->ActiveToken == cancel->Token && cancel->Token != 0)
                    {
                        if (m_DeterministicSim)
                        {
                            // A denied start never entered the simulator, so suppress its internal refusal.
                            if (slot->bDeniedByPolicy)
                            {
                                slot->bCancelledByScript = true;
                                slot->bCompleted = true;
                            }
                            continue;
                        }
                        slot->bCancelledByScript = true;
                        entry.PendingHostCancel = true;
                        entry.Ticket.Token = cancel->Token; // Ack correlation only. Never issued to the host.
                    }
                }
            }
            else
                ++m_Stats.GhostDrops;
            continue;
        }
        const auto token = ReadUnaligned<std::uint32_t>(message.Payload + meta->TokenOffset);
        if (token == 0)
            continue;
        auto& slot = *m_Handles.FindInFlight(entry.Target);
        // Action tokens progress monotonically, including wraparound from UINT32_MAX to 1.
        const std::uint32_t advance = token - slot.ActiveToken;
        if (slot.LastDispatchedEpoch == subject.HostEpoch && (advance == 0 || advance >= (1u << 31)))
        {
            entry.Status = LF_TICKET_DUPLICATE_SKIP;
            continue;
        }
        slot = {token, entry.Target, subject.HostEpoch, subject.HostEpoch, false, false};
        entry.Ticket = {m_RuntimeId, entry.Target, token, subject.HostEpoch, 0};
        issued = true;
        m_Inbound->AlignPendingMigration(entry.Target);
        if (ResolvePayload(message, nullptr, meta))
        {
            entry.Status = LF_TICKET_OK;
            if (filter && !PermitIntent(message, entry.Target, true))
            {
                slot.bDeniedByPolicy = true;
                entry.Denied = rejected = true;
                if (m_State == RuntimeState::Faulted)
                    return;
            }
        }
        else
        {
            ++m_Stats.GhostDrops;
            if (filter)
            {
                entry.Status = LF_TICKET_OK;
                slot.bDeniedByPolicy = true;
                entry.Denied = rejected = true;
            }
            else if (!m_DeterministicSim && SubmitActionDone(entry.Ticket, Core::ActionResult::Failed) != BufferStatus::Ok)
                return;
        }
    }

    // Only the final token for an entity owns its in-flight slot when the frame opens.
    for (std::uint32_t i = 0; issued && i < m_TicketCount; ++i)
    {
        auto& entry = m_Tickets[i];
        if (entry.Status != LF_TICKET_OK)
            continue;
        const auto* slot = m_Handles.FindInFlight(entry.Target);
        if (slot->ActiveToken != entry.Ticket.Token || slot->bCancelledByScript)
            entry.Status = LF_TICKET_INVALID;
    }
    if (filter && (rejected || std::any_of(m_Tickets.get(), m_Tickets.get() + m_TicketCount, [](const TicketEntry& e) {
            return e.Status != LF_TICKET_OK && e.Status != LF_TICKET_NO_TICKET_VALID;
        })))
        CompactDenied();
}

BufferSlice Runtime::GetOutboundView() const
{
    return IsOwner() && m_State == RuntimeState::Running &&
        (m_Phase == FramePhase::Ready || m_Phase == FramePhase::Dispatching) ? m_Outbound->View() : BufferSlice{};
}

BufferSlice Runtime::GetInboundView() const
{
    if (!GetOutboundView().Data)
        return {};
    const auto& storage = m_Inbound->FrontStorage();
    return {storage.Data(), storage.Size()};
}

void Runtime::AdvanceDeterministicSim()
{
    if (!m_DeterministicSim)
        return;
    std::size_t offset = sizeof(FrameHeader);
    MessageView message;
    for (std::uint32_t i = 0; i < m_TicketCount && m_State == RuntimeState::Running; ++i)
    {
        m_Outbound->ReadNext(offset, message);
        const auto& entry = m_Tickets[i];
        if (entry.Status == LF_TICKET_OK || entry.Status == LF_TICKET_NO_TICKET_VALID)
            m_DeterministicSim->Consume(message, entry.Target, entry.Status == LF_TICKET_OK ? &entry.Ticket : nullptr);
        else if (entry.Ticket.Token != 0 && m_Handles.FindInFlight(entry.Target)->ActiveToken == entry.Ticket.Token)
            SubmitActionDone(entry.Ticket, Core::ActionResult::Failed,
                ProducerKey::Make(ProducerDomain::DeterministicSimEntity, entry.Target.GetEntityId(), 1));
    }
    if (m_State == RuntimeState::Running)
        m_DeterministicSim->Advance(m_DeterministicDtMs);
}

RuntimeNativeMemoryStats Runtime::GetNativeMemoryStats() const
{
    RuntimeNativeMemoryStats stats;
    if (!IsOwner()) return stats;
    stats.VMBytes = m_Stats.VMBytes;
    stats.HandleRegistryBytes = m_Handles.m_Slots.capacity() * sizeof(HandleRegistry::Slot);
    stats.ReservedBytes = sizeof(Runtime) + m_TicketCapacity * sizeof(TicketEntry) +
        m_RangeDispatchers.capacity() * sizeof(Range) + m_Queries.capacity() * sizeof(NativeFnMeta);
    if (m_DispatchPayload) stats.ReservedBytes += m_Schema.GetMaxHandlePayloadSize();
    if (m_Inbound)
    {
        const auto& inbound = *m_Inbound;
        stats.InboundBufferBytes = inbound.m_Front.Capacity();
        stats.ControlQueueBytes = inbound.m_ControlCapacity * sizeof(InboundBuffer::PendingControl);
        stats.ReservedBytes += sizeof(InboundBuffer) + inbound.m_MigrationCapacity * sizeof(std::size_t) +
            inbound.m_EventCapacity * sizeof(InboundBuffer::PendingEvent) + inbound.m_PayloadCapacity +
            inbound.m_SortCapacity * sizeof(InboundBuffer::SortEntry);
    }
    if (m_Outbound)
    {
        stats.OutboundBufferBytes = m_Outbound->Storage().Capacity();
        stats.ReservedBytes += sizeof(OutboundBuffer);
    }
    if (m_Staging)
    {
        stats.ReservedBytes += sizeof(InboundStaging);
        m_Staging->MemoryUsage(stats.WorkerShardBytes, stats.WorkerRecordBytes, stats.WorkerPayloadBytes);
    }
    return stats;
}

std::uint32_t Runtime::GetOutboundCapacity() const
{
    return GetOutboundView().Data ? static_cast<std::uint32_t>(m_Outbound->Storage().Capacity()) : 0;
}

TicketAcquireStatus Runtime::AcquireActionTicket(std::uint32_t outboundMsgIndex, ActionTicket& outTicket)
{
    outTicket = {};
    if (!GetOutboundView().Data || outboundMsgIndex >= m_TicketCount)
        return LF_TICKET_INVALID;
    auto& entry = m_Tickets[outboundMsgIndex];
    const auto subject = m_Handles.ResolveById(entry.Target.GetEntityId());
    if (!entry.Target.IsZero() && subject.Handle.IsZero())
        return LF_TICKET_INVALID;
    if (entry.Status != LF_TICKET_OK && entry.Status != LF_TICKET_NO_TICKET_VALID)
        return entry.Status;
    if (!m_DeterministicSim && entry.Status == LF_TICKET_OK &&
        (entry.Ticket.Handle != subject.Handle || entry.Ticket.StartEpoch != subject.HostEpoch))
        return LF_TICKET_INVALID;

    auto offset = std::size_t{entry.MessageOffset};
    MessageView message;
    m_Outbound->ReadNext(offset, message);
    if (!ResolvePayload(message, nullptr))
    {
        ++m_Stats.GhostDrops;
        if (!m_DeterministicSim && entry.Status == LF_TICKET_OK && !entry.HandedOff)
            SubmitActionDone(entry.Ticket, Core::ActionResult::Failed);
        entry.Status = LF_TICKET_INVALID;
        return LF_TICKET_INVALID;
    }
    if (entry.Status == LF_TICKET_OK)
    {
        if (m_DeterministicSim)
            return LF_TICKET_NO_TICKET_VALID;
        outTicket = entry.Ticket;
        entry.HandedOff = true;
    }
    MarkCancelDelivered(entry);
    return entry.Status;
}

void Runtime::MarkCancelDelivered(TicketEntry& entry)
{
    if (!entry.PendingHostCancel)
        return;
    auto* slot = m_Handles.FindInFlight(entry.Target);
    if (slot && slot->bCancelledByScript && slot->ActiveToken == entry.Ticket.Token)
        slot->bHostCancelDelivered = true;
    entry.HandedOff = true;
    entry.PendingHostCancel = false;
}

void Runtime::DispatchMessage(MessageView message, TicketEntry& entry)
{
    if (entry.Status != LF_TICKET_OK && entry.Status != LF_TICKET_NO_TICKET_VALID)
        return;
    const auto subject = m_Handles.ResolveById(entry.Target.GetEntityId());
    const auto* ticket = !m_DeterministicSim && entry.Status == LF_TICKET_OK ? &entry.Ticket : nullptr;
    if ((!entry.Target.IsZero() && subject.Handle.IsZero()) ||
        (ticket && (ticket->Handle != subject.Handle || ticket->StartEpoch != subject.HostEpoch)))
    {
        ++m_Stats.GhostDrops;
        return;
    }
    const auto* meta = m_Schema.FindMessageMeta(message.MessageId);
    IBufferDispatcher* dispatcher = nullptr;
    if (IsDebugMessage(message.MessageId))
        dispatcher = m_DebugDispatcher;
    else if (meta->Dispatch == DispatchMode::HostExecutor)
        dispatcher = m_HostDispatchers[static_cast<std::uint8_t>(subject.Handle.GetHostType())];
    else if (meta->Dispatch == DispatchMode::Range)
    {
        const auto position = std::lower_bound(m_RangeDispatchers.begin(), m_RangeDispatchers.end(), message.MessageId,
            [](const Range& range, std::uint16_t id) { return range.Last < id; });
        if (position != m_RangeDispatchers.end() && position->First <= message.MessageId)
            dispatcher = position->Dispatcher;
    }
    bool accepted = false;
    ActionTicket rejectionTicket = ticket ? *ticket : ActionTicket{};
    if (dispatcher && meta->VisitHandles)
    {
        if (ResolvePayload(message, m_DispatchPayload.get(), meta))
            message.Payload = m_DispatchPayload.get();
        else
        {
            ++m_Stats.GhostDrops;
            dispatcher = nullptr;
        }
    }
    if (dispatcher)
    {
        message.Target = subject.Handle;
        entry.HandedOff = ticket != nullptr;
        MarkCancelDelivered(entry);
        // Rebind can replace the rejection credential while this executor runs.
        m_ActiveDispatchTicket = ticket ? &rejectionTicket : nullptr;
        accepted = dispatcher->Dispatch(message, subject.Handle, ticket);
        m_ActiveDispatchTicket = nullptr;
    }
    if (!accepted && rejectionTicket.Token != 0)
        SubmitActionDone(rejectionTicket, Core::ActionResult::Failed);
}

void Runtime::NotifyOutbound()
{
    if (m_Config.OnOutboundReady && m_State == RuntimeState::Running)
    {
        const auto view = m_Outbound->View();
        m_Config.OnOutboundReady(m_Config.UserData, view.Data, static_cast<std::uint32_t>(view.Size),
            m_TicketCount, m_FrameIndex);
    }
}

void Runtime::DispatchOutbound()
{
    if (!IsOwner() || m_State != RuntimeState::Running || m_Phase != FramePhase::Ready || m_Dispatched)
        return;
    m_Phase = FramePhase::Dispatching;
    m_Dispatched = true;
    std::size_t offset = sizeof(FrameHeader);
    MessageView message;
    for (std::uint32_t i = 0; i < m_TicketCount; ++i)
    {
        if (m_State != RuntimeState::Running)
            break;
        m_Outbound->ReadNext(offset, message);
        if (!m_Tickets[i].HandedOff)
            DispatchMessage(message, m_Tickets[i]);
    }
    NotifyOutbound();
    m_Phase = FramePhase::Ready;
}

StepResult Runtime::Step(double dt, std::uint32_t frameIndex)
{
    auto result = BeginStep(dt, frameIndex);
    if (result.Status == StepStatus::Ok)
    {
        DispatchOutbound();
        EndStep();
        if (m_State == RuntimeState::Faulted)
            return {StepStatus::Faulted};
    }
    return result;
}
}

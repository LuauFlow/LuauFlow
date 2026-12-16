// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include "luauflow/buffer.hpp"
#include "luauflow/policy.hpp"
#include "luauflow/debugger.hpp"
#include "luauflow/determinism.hpp"
#include "luauflow/dispatcher.hpp"
#include "luauflow/name_table.hpp"
#include "luauflow/numeric_formula.hpp"
#include "luauflow/presentation.hpp"

#include <array>
#include <map>
#include <optional>
#include <set>
#ifdef _MSC_VER
// MSVC's time-zone implementation uses exception handling even in unrelated callers.
#pragma warning(push)
#pragma warning(disable : 4530)
#endif
#include <chrono>
#include <thread>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

struct lua_Debug;

namespace lf
{
namespace det { class CoreDeterministicSim; }
enum class RuntimeState : std::uint8_t { Uninitialized, Booting, Running, DebugPaused, Faulted };
enum class StepStatus : std::int32_t
{
    Ok = 0, InvalidArgument = -1, InvalidState = -2, Busy = -3, Faulted = -4, DebugPaused = -5
};
enum TicketAcquireStatus : std::int32_t
{
    LF_TICKET_OK = 0,
    LF_TICKET_NO_TICKET_VALID = 1,
    LF_TICKET_DUPLICATE_SKIP = 2,
    LF_TICKET_INVALID = -1,
};

struct StepResult
{
    StepStatus Status = StepStatus::InvalidState;
    std::uint32_t BytesWritten = 0;
    std::uint32_t MessageCount = 0;
};

enum class HotReloadStatus : std::uint8_t { Ok, Failed, InvalidState, DisabledInDeterministic, RestartRequired };

struct HotReloadResult
{
    HotReloadStatus Status = HotReloadStatus::InvalidState;
    std::vector<std::string> ReloadedModules;
    std::size_t MigratedEntities = 0;
    double ElapsedMs = 0;
    std::vector<std::string> Diagnostics;
};

// Most recent attempt, including failed loads. Module times exclude nested requires.
struct ModuleLoadTimings
{
    double ElapsedMs = 0;
    double ReadMs = 0;
    double CompileMs = 0;
    double LoadMs = 0;
    double CodegenMs = 0;
    double ExecuteMs = 0;
    double SlowestModuleMs = 0;
    std::uint32_t BudgetMs = 0;
    std::uint32_t ModuleCount = 0;
    std::string SlowestModule;
    std::string TimeoutModule;
    bool TimedOut = false;
};

struct EntityDebugSnapshot
{
    std::uint64_t EntityId = 0;
    NameId ActivePath = 0;
    std::uint32_t ActionToken = 0;
    std::uint16_t HostEpoch = 0;
    bool Faulted = false;
    std::string Error;
    std::optional<SyncedState> Presentation;
};

using AllocFn = void* (*)(void*, void*, std::size_t, std::size_t);
using VfsFreeFn = void (*)(void*, std::uint8_t*);
using VfsReadFn = bool (*)(void*, const char*, std::uint8_t**, std::size_t*, bool*, VfsFreeFn*);
using LogFn = void (*)(void*, LogLevel, const char*);
using OutboundObserverFn = void (*)(void*, const std::uint8_t*, std::uint32_t, std::uint32_t, std::uint32_t);
using DeterministicScriptValidatorFn = bool (*)(void*, const char*, const char*, std::size_t);

// Optional, owner-only diagnostics. Times are inclusive nanoseconds. Script
// markers are installed by instrumented fixtures, never required by production.
struct GCTraceStamp
{
    std::uint64_t Stamp = 0, Cpu = 0, ThreadId = 0;
    int Processor = -1;
};

enum class GCReason : std::uint8_t { Idle, Maintenance, Continue, Allocation, CatchUp, MemoryLimit, Fixed };

struct RuntimeFrameTrace
{
    GCTraceStamp GCStart{}, GCEnd{};
    std::uint64_t HeapBeforeGC = 0;
    std::uint64_t RuntimeId = 0;
    std::uint32_t Frame = 0, ScriptMask = 0;
    std::uint64_t Staging = 0, Seal = 0, Resume = 0, Validate = 0, Tickets = 0, ExplicitGC = 0;
    std::array<std::uint64_t, 8> Script{}; // preflight, dispatch, timer, scheduler, HFSM, post, decode, write
    std::uint64_t Interrupts = 0, Safepoints = 0, ClockReads = 0;
    std::array<std::uint64_t, 5> GCPhase{}, AssistPhase{}; // Luau 0.750 pause, mark, remark, atomic, sweep
    std::uint64_t GCSteps = 0, Assists = 0, Cycles = 0;
    std::uint32_t GCBudgetKB = 0, GCWorkKB = 0, GCSegments = 0; // requested, submitted, calls
    GCReason GCSchedule = GCReason::Idle;
    std::uint64_t GCNewBytes = 0, GCLiveHeap = 0, GCDebtBytes = 0;
    std::uint32_t GCCycleFrames = 0, GCGrowingCycles = 0;
    std::uint64_t HeapBytes = 0, VMBytes = 0, AllocatedBytes = 0, FreedBytes = 0;
};

struct RuntimeTraceRing
{
    RuntimeFrameTrace* Frames = nullptr; // host-owned, exclusive until shutdown
    std::size_t Capacity = 0;
    std::size_t Written = 0;
    void (*SampleGC)(GCTraceStamp&) noexcept = nullptr; // optional host timing, no VM calls
};

enum class GCMode : std::uint8_t { Adaptive, Fixed };

struct RuntimePerformanceConfig
{
    GCMode GarbageCollection = GCMode::Adaptive;
    std::uint32_t WatchdogClockInterval = 1;

    constexpr bool IsValid() const
    {
        const auto n = WatchdogClockInterval;
        return (GarbageCollection == GCMode::Adaptive || GarbageCollection == GCMode::Fixed) &&
            (n == 1 || n == 8 || n == 16 || n == 32 || n == 64);
    }
};

struct RuntimeConfig
{
    AllocFn Alloc = nullptr;
    VfsReadFn ReadScript = nullptr;
    LogFn Log = nullptr;
    OutboundObserverFn OnOutboundReady = nullptr;
    void* UserData = nullptr;
    const char* EntryModule = "@luauflow/boot";
    bool EnableNativeCodegen = true;
    bool EnableDebugger = false;
    bool DeterministicExecution = false;
    std::uint32_t InitialInboundBytes = 64 * 1024;
    std::uint32_t InitialOutboundBytes = 64 * 1024;
    std::uint32_t MaxBufferBytes = 16 * 1024 * 1024;
    std::uint32_t MaxVMMemoryMB = 256;
    std::uint32_t GCStepBudgetKB = 64;
    std::uint32_t WatchdogMs = 50; // Regular frames. Zero disables all wall-clock limits.
    lf::ActionCatalog* ActionCatalog = nullptr;
    BufferAllocationPolicy InboundAllocation{};
    std::uint64_t MatchSeed = 0;
    std::uint64_t MaxDeterministicInstructions = 0; // VM interrupt safepoints per boot or logical frame.
    bool EnableCoreDeterministicSim = false;
    bool BytecodeOnly = false;
    bool EnableNumericEval = false;
    std::uint32_t NumericFormulaSafepointBudget = DefaultNumericFormulaSafepointBudget;
    std::uint32_t MaxNumericFormulaSourceBytes = DefaultMaxNumericFormulaSourceBytes;
    std::uint32_t BootWatchdogMs = 2000;
    std::uint32_t HotReloadWatchdogMs = 1000;
    std::optional<std::uint32_t> FirstStepWatchdogMs; // Unset inherits WatchdogMs, zero disables only the first frame.
    ScriptReadResult (*ReadScriptEx)(void*, const char*, std::uint8_t**, std::size_t*, bool*, VfsFreeFn*) = nullptr;
    RuntimeQueueConfig QueueConfig{};
    RuntimeTraceRing* Trace = nullptr; // opt-in diagnostics for non-deterministic worlds
    RuntimePerformanceConfig PerformanceConfig{};
};

// Owner-thread capacity snapshot. VMBytes already includes the two Luau frame buffers.
// Excludes executable pages, allocator overhead and variable-sized module/name caches.
struct RuntimeNativeMemoryStats
{
    std::uint64_t InboundBufferBytes = 0, OutboundBufferBytes = 0;
    std::uint64_t ControlQueueBytes = 0, WorkerShardBytes = 0, WorkerRecordBytes = 0, WorkerPayloadBytes = 0;
    std::uint64_t HandleRegistryBytes = 0, ReservedBytes = 0, VMBytes = 0;
};

struct RuntimeStats
{
    std::uint64_t VMBytes = 0;
    std::uint64_t PeakVMBytes = 0;
    std::uint64_t AllocatedBytes = 0;
    std::uint64_t AllocationFailures = 0;
    std::uint64_t GCNanoseconds = 0;
    std::uint64_t OverflowCount = 0;
    std::uint64_t GhostDrops = 0;
    std::uint32_t FirstStepWatchdogMs = 0;
    std::uint32_t LastStepWatchdogMs = 0;
    std::uint64_t NativeMappedRows = 0; // successful rows in this runtime generation
};

// The owning thread drives the VM and all entity mutations. Workers use InboundStaging.
class Runtime
{
public:
    LF_API Runtime();
    LF_API ~Runtime();
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    // Copies the lists. Callback state must remain valid for the lifetime of this policy.
    LF_API bool SetPolicy(const RuntimePolicy& policy);
    std::uint64_t GetPolicyHash() const { return m_PolicyHash; }
    const RuntimeResourceStats& GetResourceStats() const { return m_Resources; }
    const RuntimeFaultInfo& GetFaultInfo() const { return m_FaultInfo; }
    LF_API bool IsCurrent(RuntimeEntityRef ref) const;
    // A custom VFS receives the normalized @alias path. baseDir is used by the OS reader.
    LF_API bool RegisterScriptRoot(std::string_view alias, std::string_view baseDir);
    LF_API NumericEvalStatus RegisterNumericFormula(std::string_view virtualPath, std::uint32_t arity,
        NumericFormulaHandle& outHandle, std::uint32_t safepointBudget = 0);
    LF_API NumericEvalStatus EvaluateNumeric(NumericFormulaHandle handle, std::span<const double> inputs,
        double& outResult);
    LF_API SchemaRegistry& GetSchemaRegistry();
    LF_API bool RegisterHostDispatcher(HostType type, IBufferDispatcher* dispatcher);
    LF_API bool RegisterRangeDispatcher(std::uint16_t minId, std::uint16_t maxId, IBufferDispatcher* dispatcher);
    LF_API bool RegisterQueryProvider(IQueryProvider* provider);
    LF_API static std::vector<BuiltinFnType> GetBuiltinFnTypes();
    // The validator must apply the deterministic AST policy to the exact source bytes.
    LF_API bool RegisterDeterministicScriptValidator(DeterministicScriptValidatorFn validator, void* userData);
    // Optional override for the VFS manifest at @luauflow-gen/det_verified.manifest.
    LF_API bool RegisterDeterministicManifest(std::string_view manifestText);
    LF_API bool RegisterDebugDispatcher(IBufferDispatcher* dispatcher);

    LF_API bool Boot(const RuntimeConfig& config);
    LF_API void Shutdown();
    LF_API bool Reboot();
    LF_API RuntimeState GetState() const;
    LF_API std::uint64_t GetRuntimeId() const;
    LF_API HotReloadStatus HotReload(std::span<const std::string_view> changedModules, HotReloadResult& outResult);
    LF_API std::vector<std::string> GetLoadedProjectModules() const;
    LF_API bool GetEntityDebugSnapshots(std::span<const std::uint64_t> entities, std::vector<EntityDebugSnapshot>& outSnapshots);
    LF_API bool ReadDebugPosition(std::string_view query, std::uint64_t entityId, Vec3f& outPosition);
    LF_API std::uint64_t GetDebugGhostDrops();
    LF_API bool SetDebugOutputEnabled(bool enabled);

    // dt is in seconds. Deterministic steps use whole milliseconds.
    LF_API StepResult BeginStep(double dt, std::uint32_t frameIndex);
    // A native query on StepThread can return this result to pause the current frame.
    LF_API int BreakDebugStep(lua_State* state);
    // Continues the sealed frame. After Ok the caller can consume Outbound and end the step.
    LF_API StepResult ResumeDebugStep();
    LF_API StepResult ResumeDebugStep(DebugResumeMode mode);
    LF_API bool SetDebuggerAttached(bool attached);
    LF_API bool SetDebugBreakpoints(std::string_view source, std::span<DebugBreakpoint> breakpoints);
    LF_API bool RequestDebugPause();
    LF_API DebugStopReason GetDebugStopReason() const;
    LF_API void GetDebugStack(DebugStackVisitor visit, void* userData) const;
    LF_API bool GetDebugVariables(int frameId, DebugScope scope, DebugVariableVisitor visit, void* userData);
    LF_API bool GetDebugTable(int tableId, DebugVariableVisitor visit, void* userData);
    LF_API BufferSlice GetOutboundView() const;
    // Borrow the sealed, sorted input during the same window as Outbound.
    LF_API BufferSlice GetInboundView() const;
    LF_API std::uint32_t GetOutboundCapacity() const;
    // Acquiring a ticket hands the command to the host for external execution.
    LF_API TicketAcquireStatus AcquireActionTicket(std::uint32_t outboundMsgIndex, ActionTicket& outTicket);
    LF_API void DispatchOutbound();
    LF_API void EndStep();
    LF_API StepResult Step(double dt, std::uint32_t frameIndex);
    LF_API bool CollectGarbage();

    LF_API Handle CreateEntity(HostType type, NameId script, std::uint32_t spawnFlags,
        std::uint64_t hostUserData, std::uint32_t seed = 0);
    LF_API bool CanDestroyEntity(Handle handle) const;
    LF_API bool DestroyEntity(Handle handle, std::uint8_t reason);
    LF_API bool Rebind(Handle handle, HostType newHost, std::uint64_t newUserData,
        gen::Core::MigrationHandoffPolicy policy, Handle& outNewHandle, std::uint16_t& outNewEpoch,
        ActionTicket& outNewTicket, bool& outIssuedNewTicket);
    LF_API BufferStatus WriteInboundRaw(std::uint16_t msgId, Handle target, const void* payload,
        std::uint16_t size, ProducerKey producer = {});
    LF_API BufferStatus SubmitActionDone(const ActionTicket& ticket, gen::Core::ActionResult result);
    LF_API std::uint32_t GetActiveActionToken(Handle handle) const;
    // Unlike GetActiveActionToken, excludes queued terminal results, pending
    // reemissions and commands that have not been delivered to a host yet.
    LF_API bool HasHostActionToContinue(Handle handle) const;
    LF_API bool DrainStagingForMigration();
    LF_API void FaultExternal(const char* reason);

    LF_API NameId InternName(std::string_view name);
    LF_API const HandleRegistry& GetHandleRegistry() const;
    LF_API const NameTable& GetNameTable() const; // Reacquire the table and its strings after Boot.
    LF_API InboundStaging& GetInboundStaging(); // Borrow only during this boot. Quiesce producers before Shutdown.
    LF_API std::uint64_t GetLastFrameHash() const;
    LF_API bool GetFrameHash(std::uint32_t frameIndex, std::uint64_t& outHash) const;
    LF_API bool GetGlobalRngState(det::RngState& outState) const;
    LF_API bool SetGlobalRngState(const det::RngState& state);
    LF_API bool GetEntityRngState(std::uint64_t entityId, det::RngState& outState) const;
    LF_API bool SetEntityRngState(std::uint64_t entityId, const det::RngState& state);
    LF_API std::vector<std::uint64_t> GetEntityRngIds() const;
    LF_API det::CoreDeterministicSim* GetDeterministicSim();
    LF_API const det::CoreDeterministicSim* GetDeterministicSim() const;
    LF_API const RuntimeStats& GetStats() const;
    LF_API RuntimeNativeMemoryStats GetNativeMemoryStats() const;
    LF_API const ModuleLoadTimings& GetBootTimings() const;
    LF_API const ModuleLoadTimings& GetHotReloadTimings() const;
    LF_API ResolvedHandle CheckHandle(lua_State* state, int index) const;

private:
    friend struct RuntimeTestAccess;
    friend class det::CoreDeterministicSim;
    friend struct det::ReplayCheckpointAccess;

    enum class FramePhase { Idle, Preparing, Ready, Dispatching, Ending };
    enum class FileStatus { Missing, Failed, Found };
    using Clock = std::chrono::steady_clock;
    struct Range { std::uint16_t First, Last; IBufferDispatcher* Dispatcher; };
    struct TicketEntry
    {
        ActionTicket Ticket;
        Handle Target;
        std::uint32_t MessageOffset = 0;
        TicketAcquireStatus Status = LF_TICKET_INVALID;
        bool HandedOff = false;
        bool PendingHostCancel = false;
        bool Denied = false;
    };
    struct Module
    {
        explicit Module(std::string path) : Path(std::move(path)) {}
        std::string Path;
        int Reference = -1;
        int DebugClosure = -1;
        std::vector<int> DebugLines;
        bool Loading = false;
        bool Rejected = false;
        std::set<std::string, std::less<>> Dependencies;
    };
    struct ModuleLoad;
    enum class WatchdogPhase : std::uint8_t { None, Boot, HotReload, FirstStep, Step };
    struct Watchdog
    {
        WatchdogPhase Phase = WatchdogPhase::None;
        std::uint32_t UntilClock = 1;
        std::uint32_t BudgetMs = 0;
        Clock::time_point Started{}, Deadline{}, PausedAt{};
        lua_State* TimedOutThread = nullptr;
        bool RecoveryUsed = false;
        bool Paused = false;
    };
    void BeginWatchdog(WatchdogPhase phase);
    bool LoadExpired(Clock::time_point now);
    bool EndLoadWatchdog();
    std::string LoadDiagnostic(const ModuleLoadTimings& timings) const;
    struct Reload;
    struct ReloadCall;
    struct DebugSnapshotCall;
    struct BuiltinBinding;
    struct DebugThread { lua_State* State; int Reference = -1; };
    struct PausedThreadStack
    {
        static constexpr std::size_t MaxThreads = 64;
        std::array<DebugThread, MaxThreads> Threads{}; // StepThread first, innermost thread last.
        std::array<lua_State*, MaxThreads - 1> Interrupted{}; // Hook notification order is innermost first.
        std::size_t Count = 0;
        std::size_t InterruptCount = 0;
        bool Overflowed = false;

        std::span<DebugThread> Active() { return {Threads.data(), Count}; }
        std::span<const DebugThread> Active() const { return {Threads.data(), Count}; }
    };
    struct DebugPosition
    {
        lua_State* Thread = nullptr;
        int Depth = 0;
        int Proto = 0;
        int Line = 0;
    };

    bool IsOwner() const;
    bool CanRegister() const;
    bool CanWrite() const;
    void Log(LogLevel level, const char* message) const;
    void Fault(const char* message, FaultKind kind = FaultKind::Runtime, Resource limit = Resource::None);
    bool CheckPolicy();
    bool PermitModule(const std::string& path, std::string_view importer, bool entry = false);
    bool PermitScript(const std::string& path, const std::uint8_t* data, std::size_t size, bool bytecode);
    bool PermitIntent(const MessageView& message, Handle subject, bool async);
    void CompactDenied();
    void FailPolicyCallback(const char* message);
    ResourceUsage& Usage(Resource resource) { return m_Resources.Usage[static_cast<std::size_t>(resource)]; }
    bool Account(Resource resource, std::uint64_t value, std::uint64_t limit);
    NameId InternLimited(NameTable& names, std::string_view name);
    static thread_local Runtime* s_ActiveStep;
    static thread_local unsigned s_CallbackDepth;
    struct CallbackScope
    {
        CallbackScope() { ++s_CallbackDepth; }
        ~CallbackScope() { --s_CallbackDepth; }
    };
    void ReleaseStep() { m_TraceFrame = nullptr; if (s_ActiveStep == this) s_ActiveStep = nullptr; }
    RuntimePolicy m_Policy{};
    std::vector<std::string> m_AllowedQueries, m_AllowedModules;
    std::vector<std::uint16_t> m_AllowedIntents;
    RuntimeResourceStats m_Resources{};
    RuntimeFaultInfo m_FaultInfo{};
    // Rejections are recoverable until a protected VM boundary reports OOM.
    std::uint64_t m_RejectedVmBytes = 0;
    void RecordVmLimit();
    Resource m_LastLimit = Resource::None;
    std::uint64_t m_LastLimitValue = 0;
    void FailLoadBudget(Resource limit, std::uint64_t value);
    std::uint64_t m_PolicyHash = 0;
    bool m_InPolicy = false, m_ExecutionExceeded = false;
    std::uint32_t m_NextInboundCount = 0;
    void Close();
    void RecordBufferFailure(BufferStatus status, const char* message, bool fatal);
    ProducerKey NextControlProducer();
    BufferStatus DrainStaging();
    BufferStatus SubmitActionDone(const ActionTicket& ticket, gen::Core::ActionResult result, ProducerKey producer);
    void BuildTickets(std::uint32_t messageCount);
    void AdvanceDeterministicSim();
    bool ResolvePayload(const MessageView& message, std::uint8_t* destination, const MessageMeta* meta = nullptr) const;
    void MarkCancelDelivered(TicketEntry& entry);
    void DispatchMessage(MessageView message, TicketEntry& entry);
    std::unique_ptr<NameTable> CopyNamesForBoot() const;
    void NotifyOutbound();

    bool BootVm();
    void CloseVm();
    bool BootNumericFormulas();
    bool IsNumericFormula(std::string_view canonical) const;
    static std::uint64_t AllocateRuntimeId();
    int ResumeDebugThreads(int argumentCount);
    void CloseDebugger();
    void ClearDebugPause();
    void ClearDebugValues(std::size_t keep = 0);
    void ReleaseDebugThread(DebugThread& thread);
    void ApplyDebugBreakpoints(lua_State* state, Module& module, int closureIndex, bool enabled);
    void ReleaseModuleReferences(Module& module);
    bool FindDebugFrame(int frameId, lua_State*& thread, int& level) const;
    struct DebugVariable;
    void ReadDebugValue(lua_State* target, lua_State* source, std::string_view name, std::vector<DebugVariable>& out);
    bool PublishDebugVariables(int status, std::size_t previousRefs, const std::vector<DebugVariable>& variables,
        DebugVariableVisitor visit, void* userData);
    static DebugPosition ReadDebugPosition(lua_State* state, int level = 0);
    static void DebugBreakHook(lua_State* state, lua_Debug* info);
    static void DebugStepHook(lua_State* state, lua_Debug* info);
    static void DebugInterruptHook(lua_State* state, lua_Debug* info);
    int ProtectedCall(lua_State* state, void (*fn)(lua_State*, void*), void* context,
        std::string* error = nullptr, bool logError = true);
    StepResult ResumeFrame(int argumentCount);
    StepResult DiscardFrame();
    void FinishInboundFrame();
    void ResetGCBaseline();
    std::uint32_t SelectGCBudget();
    void FinishGCCycle(std::uint64_t live);
    bool RunGC(int command, int budget);
    std::string NormalizeModule(std::string_view request, std::string_view importer) const;
    Module* FindModule(lua_State* caller, std::string_view request, std::string_view importer, bool entry = false);
    FileStatus ReadScriptFile(const std::string& virtualPath, bool& bytecode, std::uint8_t*& bytes,
        std::size_t& size, std::size_t maxBytes = static_cast<std::size_t>(-1));
    bool LoadDeterministicManifest();
    bool ReadModule(ModuleLoad& load);
    bool LoadModule(lua_State* caller, Module& module);
    void VerifyModuleHashes(lua_State* state, int index);
    static Runtime& FromVm(lua_State* state);
    static void* AllocTrampoline(void* context, void* ptr, std::size_t oldSize, std::size_t newSize);
    static void Panic(lua_State* state, int status);
    static void Interrupt(lua_State* state, int gc);
    static void SetupVm(lua_State* state, void* context);
    static void LoadEntry(lua_State* state, void* context);
    void PushValidatedStepLoop(lua_State* state, const Module& module);
    static void CreateStepThread(lua_State* state, void* context);
    static void ExecuteModule(lua_State* state, void* context);
    static void CreateModuleThread(lua_State* state, void* context);
    static void CallReloadHook(lua_State* state, void* context);
    static void ReadDebugSnapshots(lua_State* state, void* context);
    static int ModuleScope(lua_State* state);
    static int Require(lua_State* state);
    static int PreflightInbound(lua_State* state);
    static int BindMappingDriver(lua_State* state);
    static int CompileMapping(lua_State* state);
    static int RunMapping(lua_State* state);
    static int BindBatchDriver(lua_State* state);
    static int RunBatch(lua_State* state);
    static Runtime& RequireBatch(lua_State* state);
    static int BatchIndex(lua_State* state);
    static int BatchRead(lua_State* state);
    static int BatchForward(lua_State* state);
    static int GrowOutbound(lua_State* state);
    static int InternNameNative(lua_State* state);
    static int ResolveHandleInfo(lua_State* state);
    static int Now(lua_State* state);
    static int ActionId(lua_State* state);
    static int DetRand(lua_State* state);
    static int DetRandRange(lua_State* state);
    static int DetFrame(lua_State* state);
    static int DetDt(lua_State* state);
    det::Rng& SelectRng(lua_State* state, int index);
    static int InvokeQuery(lua_State* state);
    static std::span<const BuiltinBinding> BuiltinBindings();
    static void InstallBindings(lua_State* state, Runtime& runtime);

    const std::thread::id m_Owner;
    RuntimeState m_State = RuntimeState::Uninitialized;
    FramePhase m_Phase = FramePhase::Idle;
    RuntimeConfig m_Config;
    std::string m_EntryModule;
    std::uint64_t m_RuntimeId = 0;
    std::uint64_t m_ControlSequence = 0;
    std::uint64_t m_LastFrameHash = 0;
    struct FrameHash { std::uint32_t Index = 0; std::uint64_t Hash = 0; };
    std::array<FrameHash, 1024> m_FrameHashes{};
    std::size_t m_FrameHashNext = 0;
    std::size_t m_FrameHashCount = 0;
    std::uint32_t m_FrameIndex = 0;
    ActionTicket* m_ActiveDispatchTicket = nullptr;
    bool m_HasFrame = false;
    bool m_Dispatched = false;
    double m_LogicalTime = 0;
    RuntimeStats m_Stats;
    RuntimeFrameTrace* m_TraceFrame = nullptr;
    Clock::time_point m_TraceTime{}, m_TraceGC{};
    std::array<Clock::time_point, 8> m_ScriptTimes{};
    bool m_InsideGC = false;
    bool m_ExplicitGC = false;
    struct GCPressure
    {
        std::uint64_t Heap = 0, Allocated = 0;
        std::uint64_t LiveHeap = 0, Debt = 0;
        unsigned IdleFrames = 0, CycleFrames = 0, GrowingCycles = 0;
        GCReason Reason = GCReason::Idle;
    } m_GCPressure;
    static int TraceMarker(lua_State* state);
    void FinishTracePart(std::uint64_t RuntimeFrameTrace::* field);
    SchemaRegistry m_Schema;
    HandleRegistry m_Handles;
    std::unique_ptr<NameTable> m_Names;
    std::unique_ptr<InboundStaging> m_Staging;
    std::unique_ptr<InboundBuffer> m_Inbound;
    std::size_t m_PendingRngDespawns = 0;
    std::unique_ptr<OutboundBuffer> m_Outbound;
    std::unique_ptr<det::CoreDeterministicSim> m_DeterministicSim;
    std::array<IBufferDispatcher*, 256> m_HostDispatchers{};
    std::vector<Range> m_RangeDispatchers;
    IBufferDispatcher* m_DebugDispatcher = nullptr;
    std::unique_ptr<std::uint8_t[]> m_DispatchPayload;
    std::unique_ptr<TicketEntry[]> m_Tickets;
    std::uint32_t m_TicketCount = 0;
    std::uint32_t m_TicketCapacity = 0;
    std::vector<NativeFnMeta> m_Queries;
    DeterministicScriptValidatorFn m_ValidateDeterministicScript = nullptr;
    void* m_ScriptValidatorData = nullptr;
    det::VerifiedBytecodeManifest m_DeterministicManifest;
    bool m_ManifestInjected = false;
    det::Rng m_MatchRng;
    std::map<std::uint64_t, det::Rng> m_EntityRngs;
    std::uint64_t m_DeterministicInterrupts = 0;
    bool m_DeterministicBudgetExceeded = false;
    std::uint32_t m_DeterministicDtMs = 0;
    std::map<std::string, std::string, std::less<>> m_Roots;
    std::map<std::string, Module, std::less<>> m_Modules;
    struct NumericFormulaModule
    {
        std::string Path;
        std::uint32_t Arity;
        int Reference = -1;
    };
    struct NumericFormula
    {
        std::uint32_t ModuleIndex;
        std::uint32_t Budget;
    };
    std::vector<NumericFormulaModule> m_NumericFormulaModules;
    std::vector<NumericFormula> m_NumericFormulas;
    std::uint64_t m_PendingNumericRuntimeId = 0;
    lua_State* m_FormulaThread = nullptr;
    std::uint32_t m_NumericSafepointsRemaining = 0;
    bool m_InNumericEval = false;
    bool m_NumericBudgetExceeded = false;
    Reload* m_Reload = nullptr;
    Module* m_ExecutingModule = nullptr;
    lua_State* m_Lua = nullptr;
    lua_State* m_StepThread = nullptr;
    int m_TrampolineRef = -1;
    int m_GlobalsRef = -1;
    int m_EntryRef = -1;
    int m_StepThreadRef = -1;
    bool m_Codegen = false;
    bool m_DebuggerAttached = false;
    bool m_DebugPauseRequested = false;
    bool m_DebugStepArmed = false;
    bool m_DebugSkipBreakpoint = false;
    DebugStopReason m_DebugStopReason = DebugStopReason::Pause;
    DebugResumeMode m_DebugMode = DebugResumeMode::Continue;
    DebugPosition m_DebugOrigin;
    DebugPosition m_DebugLocation;
    PausedThreadStack m_PausedThreads;
    std::map<std::string, std::vector<DebugBreakpoint>, std::less<>> m_DebugBreakpoints;
    std::vector<int> m_DebugValueRefs;
    bool m_DebugOutputEnabled = false;
    // Non-owning, valid only on the Step coroutine during a non-yieldable callback.
    struct BatchBorrow
    {
        const void* View = nullptr;
        const MessageMeta* Meta = nullptr;
        std::uint64_t RuntimeId = 0;
        std::uint32_t Frame = 0, First = 0, Count = 0;
        Handle Target{};
    } m_Batch;
    std::uint64_t m_BatchSequence = 0;
    bool m_InboundChecked = false;
    Watchdog m_Watchdog;
    bool m_FirstStepPending = true;
    ModuleLoadTimings m_BootTimings, m_HotReloadTimings;
    ModuleLoadTimings* m_LoadTimings = nullptr;
    ModuleLoad* m_TimedLoad = nullptr;
    unsigned m_ModuleLoadDepth = 0;
};
}

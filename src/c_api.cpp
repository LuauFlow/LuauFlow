// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/c_api.h"

#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"
#include "luauflow/runtime.hpp"

#include "luauflow/replay.hpp"
#include <lua.h>
#include <lualib.h>

#include <chrono>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <deque>
#include <new>
#include <utility>

namespace
{
struct Query final : lf::IQueryProvider
{
    LfRuntime* Owner = nullptr;
    std::string Name, Signature;
    LfQueryFn Fn = nullptr;
    void* Data = nullptr;
    uint8_t Kinds[LF_QUERY_MAX_ARGS]{};
    uint8_t Arity = 0, Return = 0;
    bool Nullable = false;
    lf::NativeFnMeta Meta;

    const lf::NativeFnMeta* GetFunctions(std::size_t& count) const override
    {
        count = 1;
        return &Meta;
    }
};
}

struct LfRuntime
{
    LfRuntimeConfigC Config{};
    struct WatchdogOverrides { uint32_t Boot, HotReload, FirstStep; };
    std::optional<WatchdogOverrides> Watchdogs;
    std::string EntryModule;
    LfVfsFreeFn ReleaseScript = nullptr;
    LfDeterministicScriptValidatorFn ValidateScript = nullptr;
    void* ValidatorData = nullptr;
    uint64_t MatchSeed = 0;
    uint64_t MaxDeterministicInstructions = 0;
    bool EnableNumericEval = false;
    uint32_t NumericFormulaSafepointBudget = lf::DefaultNumericFormulaSafepointBudget;
    uint32_t MaxNumericFormulaSourceBytes = lf::DefaultMaxNumericFormulaSourceBytes;
    const std::thread::id Owner = std::this_thread::get_id();
    mutable unsigned CallDepth = 0;
    bool InHostCallback = false;
    LfOutboundCallback StepCallback = nullptr;
    void* StepCallbackData = nullptr;
    bool SchemasRegistered = false;
    bool Borrowed = false;
    uint32_t SampleFrame = 0;
    uint64_t NativeStepNs = 0;
    uint64_t CallbackNs = 0;
    bool UsedActionId[256]{};
    bool EnableSim = false;
    bool HasCatalog = false;
    lf::ActionCatalog Catalog;
    std::deque<Query> Queries; // Stable addresses until after native teardown.
    lf::RuntimePolicy Policy;
    lf::RuntimeQueueConfig Queues;
    lf::RuntimePerformanceConfig Performance;
    std::vector<std::string> ModuleRules, QueryRules;
    std::vector<uint16_t> IntentRules;
    LfModulePolicyFn ModuleFn = nullptr;
    LfIntentAuthorizerFn IntentFn = nullptr;
    LfScriptValidatorFn ScriptFn = nullptr;
    LfVfsReadFn ExtendedReader = nullptr;
    mutable lf::Runtime Runtime;
};

namespace
{
// Check the immutable owner before reading any mutable per-runtime state.
bool CanEnter(const LfRuntime* rt)
{
    return rt && rt->Owner == std::this_thread::get_id() && !rt->InHostCallback;
}

using SampleClock = std::chrono::steady_clock;
uint64_t ElapsedNs(SampleClock::time_point start)
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        SampleClock::now() - start).count());
}

// Only wrap host code. No Luau API that can longjmp is called in this scope.
// Outbound dispatch is intentionally separate: acquire, submit and numeric evaluation
// are part of the public dispatch contract.
struct HostCallback
{
    explicit HostCallback(LfRuntime& rt) : Runtime(rt) { Runtime.InHostCallback = true; }
    ~HostCallback() { Runtime.InHostCallback = false; }
    LfRuntime& Runtime;
};

struct RuntimeCall
{
    explicit RuntimeCall(const LfRuntime& runtime) : Runtime(runtime) { ++Runtime.CallDepth; }
    ~RuntimeCall() { --Runtime.CallDepth; }
    const LfRuntime& Runtime;
};

int32_t StatusCode(lf::BufferStatus status) { return -static_cast<int32_t>(status); }
}

void lf_runtime_config_init(LfRuntimeConfigC* cfg)
{
    if (!cfg)
        return;
    const lf::RuntimeConfig defaults;
    *cfg = {};
    cfg->EntryModule = defaults.EntryModule;
    cfg->InitialInboundBytes = defaults.InitialInboundBytes;
    cfg->InitialOutboundBytes = defaults.InitialOutboundBytes;
    cfg->MaxBufferBytes = defaults.MaxBufferBytes;
    cfg->MaxVMMemoryMB = defaults.MaxVMMemoryMB;
    cfg->GCStepBudgetKB = defaults.GCStepBudgetKB;
    cfg->WatchdogMs = defaults.WatchdogMs;
    cfg->EnableNativeCodegen = static_cast<uint8_t>(defaults.EnableNativeCodegen);
}

LfRuntime* lf_runtime_create(const LfRuntimeConfigC* cfg)
{
    auto* rt = new (std::nothrow) LfRuntime;
    if (!rt)
        return nullptr;
    if (cfg)
        rt->Config = *cfg;
    else
        lf_runtime_config_init(&rt->Config);
    rt->EntryModule = rt->Config.EntryModule ? rt->Config.EntryModule : lf::RuntimeConfig{}.EntryModule;
    rt->Config.EntryModule = rt->EntryModule.c_str();
    return rt;
}

void lf_runtime_destroy(LfRuntime* rt)
{
    if (CanEnter(rt) && rt->CallDepth == 0 && !rt->Borrowed)
    {
        ++rt->CallDepth;
        delete rt;
    }
}

int32_t lf_runtime_register_script_root(LfRuntime* rt, const char* alias, const char* baseDir)
{
    return CanEnter(rt) && alias && baseDir && rt->Runtime.RegisterScriptRoot(alias, baseDir) ? 0 : -1;
}

int32_t lf_runtime_register_deterministic_script_validator(LfRuntime* rt, LfDeterministicScriptValidatorFn validator,
    void* userData)
{
    if (!CanEnter(rt) || !validator || !rt->Runtime.RegisterDeterministicScriptValidator(
        [](void* context, const char* path, const char* source, size_t size) {
            auto& runtime = *static_cast<LfRuntime*>(context);
            const HostCallback callback(runtime);
            return runtime.ValidateScript(runtime.ValidatorData, path, source, size) != 0;
        }, rt))
        return -1;
    rt->ValidateScript = validator;
    rt->ValidatorData = userData;
    return 0;
}

int32_t lf_runtime_configure_watchdogs(LfRuntime* rt, uint32_t bootMs, uint32_t hotReloadMs, uint32_t firstStepMs)
{
    if (!CanEnter(rt) || rt->CallDepth != 0 ||
        (rt->Runtime.GetState() != lf::RuntimeState::Uninitialized && rt->Runtime.GetState() != lf::RuntimeState::Faulted))
        return -1;
    rt->Watchdogs = LfRuntime::WatchdogOverrides{bootMs, hotReloadMs, firstStepMs};
    return 0;
}

int32_t lf_runtime_configure_determinism(LfRuntime* rt, uint64_t matchSeed, uint64_t maxInstructions)
{
    if (!CanEnter(rt) || rt->CallDepth != 0 || (rt->Runtime.GetState() != lf::RuntimeState::Uninitialized &&
        rt->Runtime.GetState() != lf::RuntimeState::Faulted))
        return -1;
    rt->MatchSeed = matchSeed;
    rt->MaxDeterministicInstructions = maxInstructions;
    return 0;
}

int32_t lf_runtime_register_deterministic_manifest(LfRuntime* rt, const char* manifestText, size_t size)
{
    if (!CanEnter(rt) || !manifestText || rt->CallDepth != 0)
        return -1;
    const RuntimeCall call(*rt);
    return rt->Runtime.RegisterDeterministicManifest({manifestText, size}) ? 0 : -1;
}

int32_t lf_runtime_register_core_schemas(LfRuntime* rt, uint32_t optionalSchemas)
{
    constexpr uint32_t knownMask = LF_CORE_SCHEMA_PRESENTATION | LF_CORE_SCHEMA_REALTIME | LF_CORE_SCHEMA_DETERMINISM;
    if (!CanEnter(rt) || rt->SchemasRegistered || (optionalSchemas & ~knownMask) ||
        (rt->Runtime.GetState() != lf::RuntimeState::Uninitialized && rt->Runtime.GetState() != lf::RuntimeState::Faulted))
        return -1;
    auto& schema = rt->Runtime.GetSchemaRegistry();
    lf::gen::Core::RegisterSchema(schema);
    if (optionalSchemas & LF_CORE_SCHEMA_PRESENTATION)
        lf::gen::CorePresentation::RegisterSchema(schema);
    if (optionalSchemas & LF_CORE_SCHEMA_REALTIME)
        lf::gen::CoreRealtime::RegisterSchema(schema);
    if (optionalSchemas & LF_CORE_SCHEMA_DETERMINISM)
        lf::gen::CoreDeterminism::RegisterSchema(schema);
    rt->SchemasRegistered = true;
    return 0;
}

int32_t lf_runtime_boot(LfRuntime* rt)
{
    if (!CanEnter(rt) || rt->CallDepth != 0)
        return -1;
    const RuntimeCall call(*rt);
    const auto& c = rt->Config;
    lf::RuntimeConfig config;
    config.UserData = rt;
    config.EntryModule = c.EntryModule;
    config.QueueConfig = rt->Queues;
    config.PerformanceConfig = rt->Performance;
    config.InitialInboundBytes = c.InitialInboundBytes;
    config.InitialOutboundBytes = c.InitialOutboundBytes;
    config.MaxBufferBytes = c.MaxBufferBytes;
    config.MaxVMMemoryMB = c.MaxVMMemoryMB;
    config.GCStepBudgetKB = c.GCStepBudgetKB;
    config.WatchdogMs = c.WatchdogMs;
    if (rt->Watchdogs)
    {
        config.BootWatchdogMs = rt->Watchdogs->Boot;
        config.HotReloadWatchdogMs = rt->Watchdogs->HotReload;
        config.FirstStepWatchdogMs = rt->Watchdogs->FirstStep;
    }
    config.EnableNativeCodegen = c.EnableNativeCodegen != 0;
    config.DeterministicExecution = c.DeterministicExecution != 0;
    config.EnableCoreDeterministicSim = rt->EnableSim;
    config.ActionCatalog = rt->HasCatalog ? &rt->Catalog : nullptr;
    config.MatchSeed = rt->MatchSeed;
    config.MaxDeterministicInstructions = rt->MaxDeterministicInstructions;
    config.EnableNumericEval = rt->EnableNumericEval;
    config.NumericFormulaSafepointBudget = rt->NumericFormulaSafepointBudget;
    config.MaxNumericFormulaSourceBytes = rt->MaxNumericFormulaSourceBytes;
    if (c.Alloc)
        config.Alloc = [](void* ud, void* ptr, size_t oldSize, size_t newSize) {
            auto& runtime = *static_cast<LfRuntime*>(ud);
            const HostCallback callback(runtime);
            const auto& host = runtime.Config;
            return host.Alloc(host.UserData, ptr, oldSize, newSize);
        };
    if (c.ReadScript || rt->ExtendedReader)
    {
        static constexpr auto read = [](void* ud, const char* path, uint8_t** data, size_t* size,
                                bool* bytecode, lf::VfsFreeFn* release) {
            auto& runtime = *static_cast<LfRuntime*>(ud);
            const auto& host = runtime.Config;
            uint8_t isBytecode = static_cast<uint8_t>(*bytecode);
            const HostCallback callback(runtime);
            runtime.ReleaseScript = nullptr;
            const auto fn = runtime.ExtendedReader ? runtime.ExtendedReader : host.ReadScript;
            const auto found = fn(host.UserData, path, data, size, &isBytecode, &runtime.ReleaseScript);
            *bytecode = isBytecode != 0;
            if (runtime.ReleaseScript)
                *release = [](void* context, uint8_t* bytes) {
                    auto& owner = *static_cast<LfRuntime*>(context);
                    const HostCallback releaseCallback(owner);
                    std::exchange(owner.ReleaseScript, nullptr)(owner.Config.UserData, bytes);
                };
            if (!found) return lf::ScriptReadResult::Missing;
            return runtime.ExtendedReader && found != 1 ? lf::ScriptReadResult::Error : lf::ScriptReadResult::Found;
        };
        if (rt->ExtendedReader) config.ReadScriptEx = read;
        else config.ReadScript = [](void* ud, const char* path, uint8_t** data, size_t* size,
                                     bool* bytecode, lf::VfsFreeFn* release) {
            return read(ud, path, data, size, bytecode, release) == lf::ScriptReadResult::Found;
        };
    }
    if (c.Log)
        config.Log = [](void* ud, lf::LogLevel level, const char* message) {
            auto& runtime = *static_cast<LfRuntime*>(ud);
            const HostCallback callback(runtime);
            const auto& host = runtime.Config;
            host.Log(host.UserData, static_cast<uint8_t>(level), message);
        };
    config.OnOutboundReady = [](void* ud, const uint8_t* data, uint32_t size, uint32_t count, uint32_t frame) {
        auto& runtime = *static_cast<LfRuntime*>(ud);
        if (runtime.StepCallback)
        {
            const LfBufferSlice slice{data, size, runtime.Runtime.GetOutboundCapacity(), count};
            const auto start = SampleClock::now();
            runtime.StepCallback(runtime.StepCallbackData, &slice, frame);
            runtime.CallbackNs += ElapsedNs(start);
        }
        const auto& host = runtime.Config;
        if (host.OnOutboundReady)
        {
            const auto start = SampleClock::now();
            host.OnOutboundReady(host.UserData, data, size, count, frame);
            runtime.CallbackNs += ElapsedNs(start);
        }
    };
    if (rt->Runtime.GetState() == lf::RuntimeState::Uninitialized)
    {
        auto policy = rt->Policy;
        std::vector<const char*> modules, queries;
        for (const auto& entry : rt->ModuleRules) modules.push_back(entry.c_str());
        for (const auto& entry : rt->QueryRules) queries.push_back(entry.c_str());
        policy.Modules = modules;
        policy.Queries = queries;
        policy.Intents = rt->IntentRules;
        policy.UserData = rt;
        if (rt->ModuleFn)
            policy.CheckModule = [](void* ud, const lf::ModuleAccessContext& ctx) {
                auto& owner = *static_cast<LfRuntime*>(ud);
                const HostCallback callback(owner);
                return owner.ModuleFn(owner.Config.UserData, ctx.Importer, ctx.RequestedModule, ctx.IsEntryModule, ctx.IsHotReload);
            };
        if (rt->ScriptFn)
            policy.ValidateScript = [](void* ud, const lf::ScriptValidationContext& ctx) {
                auto& owner = *static_cast<LfRuntime*>(ud);
                const HostCallback callback(owner);
                return owner.ScriptFn(owner.Config.UserData, ctx.Path, ctx.Data, ctx.Size, ctx.IsBytecode, ctx.IsHotReload);
            };
        if (rt->IntentFn)
            policy.AuthorizeIntent = [](void* ud, const lf::IntentAuthorizationContext& ctx) {
                auto& owner = *static_cast<LfRuntime*>(ud);
                const HostCallback callback(owner);
                return owner.IntentFn(owner.Config.UserData, ctx.RuntimeId, ctx.FrameIndex, ctx.MessageId, ctx.Subject.Raw,
                    ctx.Payload, ctx.PayloadSize, ctx.HasAsyncToken);
            };
        if (!rt->Runtime.SetPolicy(policy)) return -1;
    }
    if (!rt->Runtime.Boot(config))
        return -1;
    rt->SampleFrame = 0;
    rt->NativeStepNs = rt->CallbackNs = 0;
    return 0;
}

int32_t lf_runtime_configure_numeric_eval(LfRuntime* rt, uint8_t enabled, uint32_t defaultSafepointBudget,
    uint32_t maxSourceBytes)
{
    if (!rt || enabled > 1 || (enabled && (!defaultSafepointBudget || !maxSourceBytes)))
        return LF_NUMERIC_INVALID_ARGUMENT;
    if (!CanEnter(rt) || rt->CallDepth != 0 ||
        (rt->Runtime.GetState() != lf::RuntimeState::Uninitialized && rt->Runtime.GetState() != lf::RuntimeState::Faulted))
        return LF_NUMERIC_INVALID_STATE;
    rt->EnableNumericEval = enabled != 0;
    rt->NumericFormulaSafepointBudget = defaultSafepointBudget;
    rt->MaxNumericFormulaSourceBytes = maxSourceBytes;
    return LF_NUMERIC_OK;
}

int32_t lf_runtime_register_numeric_formula(LfRuntime* rt, const char* virtualPath, uint32_t arity,
    uint32_t safepointBudget, LfNumericFormulaHandle* outHandle)
{
    if (!outHandle)
        return LF_NUMERIC_INVALID_ARGUMENT;
    *outHandle = {};
    if (!rt || !virtualPath)
        return LF_NUMERIC_INVALID_ARGUMENT;
    if (!CanEnter(rt) || rt->CallDepth != 0)
        return LF_NUMERIC_INVALID_STATE;
    const RuntimeCall call(*rt);
    lf::NumericFormulaHandle handle;
    const auto result = rt->Runtime.RegisterNumericFormula(virtualPath, arity, handle, safepointBudget);
    *outHandle = {handle.RuntimeId, handle.FormulaIndex, handle.Generation};
    return static_cast<int32_t>(result);
}

int32_t lf_runtime_evaluate_numeric(LfRuntime* rt, LfNumericFormulaHandle handle,
    const double* inputs, uint32_t inputCount, double* outResult)
{
    if (!rt || !outResult || (!inputs && inputCount) || inputCount > lf::MaxNumericFormulaArity)
        return LF_NUMERIC_INVALID_ARGUMENT;
    if (!CanEnter(rt))
        return LF_NUMERIC_INVALID_STATE;
    const RuntimeCall call(*rt);
    return static_cast<int32_t>(rt->Runtime.EvaluateNumeric(
        {handle.RuntimeId, handle.FormulaIndex, handle.Generation}, {inputs, inputCount}, *outResult));
}

int32_t lf_runtime_begin_step(LfRuntime* rt, double dt, uint32_t frameIndex)
{
    if (!CanEnter(rt))
        return -1;
    const RuntimeCall call(*rt);
    const auto start = SampleClock::now();
    const auto status = rt->Runtime.BeginStep(dt, frameIndex).Status;
    if (status == lf::StepStatus::Ok)
    {
        rt->NativeStepNs = ElapsedNs(start);
        rt->SampleFrame = frameIndex;
        rt->Borrowed = true;
    }
    return static_cast<int32_t>(status);
}

int32_t lf_outbound_view(const LfRuntime* rt, LfBufferSlice* outSlice)
{
    if (!outSlice)
        return -1;
    *outSlice = {};
    if (!CanEnter(rt))
        return -1;
    const auto view = rt->Runtime.GetOutboundView();
    if (!view.Data)
        return -1;
    const auto header = lf::ReadUnaligned<lf::FrameHeader>(view.Data);
    *outSlice = {view.Data, static_cast<uint32_t>(view.Size), rt->Runtime.GetOutboundCapacity(), header.MessageCount};
    return 0;
}

int32_t lf_acquire_action_ticket(const LfRuntime* rt, uint32_t outboundMsgIndex, LfActionTicketC* outTicket)
{
    if (!outTicket)
        return LF_TICKET_INVALID;
    *outTicket = {};
    if (!CanEnter(rt))
        return LF_TICKET_INVALID;
    const RuntimeCall call(*rt);
    lf::ActionTicket native;
    const auto status = rt->Runtime.AcquireActionTicket(outboundMsgIndex, native);
    if (status == lf::LF_TICKET_OK)
        *outTicket = {native.RuntimeId, native.Handle.Raw, native.Token, native.StartEpoch, native.Reserved};
    return status;
}

void lf_runtime_end_step(LfRuntime* rt)
{
    if (CanEnter(rt) && rt->Borrowed)
    {
        const RuntimeCall call(*rt);
        rt->Borrowed = false;
        rt->CallbackNs = 0;
        const auto start = SampleClock::now();
        rt->Runtime.EndStep();
        const auto elapsed = ElapsedNs(start);
        if (elapsed > rt->CallbackNs)
            rt->NativeStepNs += elapsed - rt->CallbackNs;
    }
}

int32_t lf_runtime_step_with_callback(LfRuntime* rt, double dt, uint32_t frameIndex,
    LfOutboundCallback cb, void* userData)
{
    if (!CanEnter(rt) || !cb)
        return -1;
    const RuntimeCall call(*rt);
    const auto status = lf_runtime_begin_step(rt, dt, frameIndex);
    if (status != 0)
        return status;
    rt->StepCallback = cb;
    rt->StepCallbackData = userData;
    lf_runtime_end_step(rt);
    rt->StepCallback = nullptr;
    rt->StepCallbackData = nullptr;
    return rt->Runtime.GetState() == lf::RuntimeState::Faulted ? static_cast<int32_t>(lf::StepStatus::Faulted) : 0;
}

int32_t lf_runtime_get_frame_hash(const LfRuntime* rt, uint32_t frameIndex, uint64_t* outHash)
{
    return CanEnter(rt) && outHash && rt->Runtime.GetFrameHash(frameIndex, *outHash) ? 0 : -1;
}

int32_t lf_runtime_get_global_rng_state(const LfRuntime* rt, uint64_t outState[4])
{
    lf::det::RngState state;
    if (!CanEnter(rt) || !outState || !rt->Runtime.GetGlobalRngState(state))
        return -1;
    std::memcpy(outState, state.data(), sizeof(state));
    return 0;
}

int32_t lf_runtime_set_global_rng_state(LfRuntime* rt, const uint64_t words[4])
{
    if (!CanEnter(rt) || !words)
        return -1;
    lf::det::RngState state;
    std::memcpy(state.data(), words, sizeof(state));
    return rt->Runtime.SetGlobalRngState(state) ? 0 : -1;
}

int32_t lf_runtime_get_entity_rng_state(const LfRuntime* rt, uint64_t entityId, uint64_t outState[4])
{
    lf::det::RngState state;
    if (!CanEnter(rt) || !outState || !rt->Runtime.GetEntityRngState(entityId, state))
        return -1;
    std::memcpy(outState, state.data(), sizeof(state));
    return 0;
}

int32_t lf_runtime_set_entity_rng_state(LfRuntime* rt, uint64_t entityId, const uint64_t words[4])
{
    if (!CanEnter(rt) || !words)
        return -1;
    lf::det::RngState state;
    std::memcpy(state.data(), words, sizeof(state));
    return rt->Runtime.SetEntityRngState(entityId, state) ? 0 : -1;
}

LfHandle lf_entity_create(LfRuntime* rt, uint8_t hostType, LfNameId script, uint32_t spawnFlags, uint64_t hostUserData)
{
    return lf_entity_create_seeded(rt, hostType, script, spawnFlags, hostUserData, 0);
}

void lf_entity_destroy(LfRuntime* rt, LfHandle h, uint8_t reason)
{
    (void)lf_entity_try_destroy(rt, h, reason);
}

LfNameId lf_intern_name(LfRuntime* rt, const char* utf8Name)
{
    return CanEnter(rt) && utf8Name ? rt->Runtime.InternName(utf8Name) : 0;
}

int32_t lf_inbound_write_raw(LfRuntime* rt, uint16_t msgId, LfHandle target, const void* payload, uint16_t size)
{
    return lf_inbound_write_raw_with_producer(rt, msgId, target, payload, size, 0, 0);
}

int32_t lf_inbound_write_raw_with_producer(LfRuntime* rt, uint16_t msgId, LfHandle target, const void* payload,
    uint16_t size, uint64_t producerId, uint32_t localSeq)
{
    if (!CanEnter(rt))
        return -1;
    const RuntimeCall call(*rt);
    return StatusCode(rt->Runtime.WriteInboundRaw(msgId, {target}, payload, size, {producerId, localSeq}));
}

int32_t lf_submit_action_done(LfRuntime* rt, const LfActionTicketC* ticket, uint8_t actionResult)
{
    if (!CanEnter(rt) || !ticket)
        return -1;
    const RuntimeCall call(*rt);
    return StatusCode(rt->Runtime.SubmitActionDone(
        {ticket->RuntimeId, {ticket->Handle}, ticket->Token, ticket->StartEpoch, ticket->Reserved},
        static_cast<lf::gen::Core::ActionResult>(actionResult)));
}

namespace
{
bool BeforeBoot(const LfRuntime* rt)
{
    return CanEnter(rt) && !rt->CallDepth && rt->Runtime.GetState() == lf::RuntimeState::Uninitialized;
}

bool Idle(const LfRuntime* rt)
{
    return CanEnter(rt) && !rt->CallDepth && rt->Runtime.GetState() == lf::RuntimeState::Running &&
        !rt->Runtime.GetOutboundView().Data;
}

int InvokeHostQuery(lua_State* state, lf::Runtime& runtime, void* context)
{
    const auto& query = *static_cast<Query*>(context);
    if (lua_gettop(state) != query.Arity)
        luaL_error(state, "query argument count mismatch");
    LfQueryArgC args[LF_QUERY_MAX_ARGS]{};
    for (int i = 0; i < query.Arity; ++i)
    {
        auto& arg = args[i];
        arg.Kind = query.Kinds[i];
        const int index = i + 1;
        switch (arg.Kind)
        {
        case LF_QUERY_ENTITY:
            arg.Value.EntityId = runtime.CheckHandle(state, index).Handle.GetEntityId();
            if (!arg.Value.EntityId)
                luaL_error(state, "invalid query entity");
            break;
        case LF_QUERY_NUMBER:
            if (lua_type(state, index) != LUA_TNUMBER)
                luaL_error(state, "expected a number");
            arg.Value.Number = lua_tonumber(state, index);
            if (!std::isfinite(arg.Value.Number))
                luaL_error(state, "nonfinite query argument");
            break;
        case LF_QUERY_VEC3:
            if (lua_type(state, index) != LUA_TVECTOR)
                luaL_error(state, "expected a vector");
            std::memcpy(arg.Value.Vec3, lua_tovector(state, index), sizeof(arg.Value.Vec3));
            for (const float value : arg.Value.Vec3)
                if (!std::isfinite(value))
                    luaL_error(state, "nonfinite vector argument");
            break;
        case LF_QUERY_BOOL:
            if (lua_type(state, index) != LUA_TBOOLEAN)
                luaL_error(state, "expected a boolean");
            arg.Value.Boolean = static_cast<uint8_t>(lua_toboolean(state, index));
            break;
        }
    }
    LfQueryResultC result{};
    int32_t status;
    {
        // No VM access under this guard. All error paths below run after the
        // foreign stack has unwound and the callback flag has been restored.
        const HostCallback callback(*query.Owner);
        status = query.Fn(query.Data, args, query.Arity, &result);
    }
    if (status || (result.Kind != query.Return && !(query.Nullable && result.Kind == LF_QUERY_NIL)))
        luaL_error(state, "host query failed or returned an unexpected kind");
    const auto& v = result.Value;
    switch (result.Kind)
    {
    case LF_QUERY_NIL: lua_pushnil(state); break;
    case LF_QUERY_ENTITY:
        if (v.EntityId > lf::Handle::EntityIdMask || runtime.GetHandleRegistry().ResolveById(v.EntityId).Handle.IsZero())
            luaL_error(state, "invalid host query entity");
        lua_pushnumber(state, static_cast<double>(v.EntityId));
        break;
    case LF_QUERY_NUMBER:
        if (!std::isfinite(v.Number))
            luaL_error(state, "nonfinite query result");
        lua_pushnumber(state, v.Number);
        break;
    case LF_QUERY_VEC3:
        if (!std::isfinite(v.Vec3[0]) || !std::isfinite(v.Vec3[1]) || !std::isfinite(v.Vec3[2]))
            luaL_error(state, "nonfinite query vector");
        lua_pushvector(state, v.Vec3[0], v.Vec3[1], v.Vec3[2]);
        break;
    case LF_QUERY_BOOL:
        if (v.Boolean > 1)
            luaL_error(state, "invalid boolean result");
        lua_pushboolean(state, v.Boolean);
        break;
    }
    return 1;
}
}

uint32_t lf_get_abi_version(void) { return LF_ABI_VERSION; }
uint64_t lf_runtime_get_id(const LfRuntime* rt) { return CanEnter(rt) ? rt->Runtime.GetRuntimeId() : 0; }
int32_t lf_runtime_get_stats(const LfRuntime* rt, LfRuntimeStatsC* output, uint32_t outputSize)
{
    if (!CanEnter(rt) || !output || outputSize < sizeof(LfRuntimeStatsC) || rt->Borrowed || rt->CallDepth)
        return -1;
    const auto& s = rt->Runtime.GetStats();
    *output = {s.VMBytes, s.PeakVMBytes, s.AllocatedBytes, s.AllocationFailures, s.GCNanoseconds,
        s.OverflowCount, s.GhostDrops, rt->NativeStepNs, rt->SampleFrame, 0};
    return 0;
}

uint8_t lf_runtime_get_state(const LfRuntime* rt)
{
    return CanEnter(rt) ? static_cast<uint8_t>(rt->Runtime.GetState()) : static_cast<uint8_t>(LF_STATE_INVALID);
}

int32_t lf_runtime_finalize_schemas(LfRuntime* rt, uint64_t* hash)
{
    if (!BeforeBoot(rt) || !hash || !rt->SchemasRegistered)
        return -1;
    auto& registry = rt->Runtime.GetSchemaRegistry();
    if (registry.Finalize(rt->Config.DeterministicExecution != 0) != lf::SchemaStatus::Ok)
        return -1;
    *hash = registry.GetCombinedHash();
    return 0;
}

int32_t lf_runtime_fault_external(LfRuntime* rt, const char* reason)
{
    if (!CanEnter(rt) || rt->CallDepth || rt->Runtime.GetOutboundView().Data ||
        (rt->Runtime.GetState() != lf::RuntimeState::Running && rt->Runtime.GetState() != lf::RuntimeState::DebugPaused))
        return -1;
    const RuntimeCall call(*rt);
    rt->Runtime.FaultExternal(reason);
    return 0;
}

int32_t lf_entity_try_destroy(LfRuntime* rt, LfHandle h, uint8_t reason)
{
    if (!CanEnter(rt) || rt->Runtime.GetState() != lf::RuntimeState::Running)
        return LF_DESTROY_BUSY;
    if (!rt->Runtime.GetHandleRegistry().IsValidExact({h}))
        return LF_DESTROY_INVALID;
    if (!rt->Runtime.CanDestroyEntity({h}))
        return LF_DESTROY_BUSY;
    const RuntimeCall call(*rt);
    return rt->Runtime.DestroyEntity({h}, reason) ? LF_DESTROY_OK : LF_DESTROY_FAILED;
}

int32_t lf_handle_resolve_by_id(const LfRuntime* rt, uint64_t id, LfHandle* result)
{
    if (!result)
        return -1;
    *result = 0;
    if (!CanEnter(rt) || !id || id > lf::Handle::EntityIdMask || rt->Runtime.GetState() != lf::RuntimeState::Running)
        return -1;
    *result = rt->Runtime.GetHandleRegistry().ResolveById(id).Handle.Raw;
    return *result ? 0 : -1;
}

int32_t lf_runtime_register_query(LfRuntime* rt, const char* name, LfQueryFn fn, void* userData,
    const uint8_t* kinds, uint8_t arity, uint8_t returnKind, uint8_t nullable, uint8_t deterministicAllowed)
{
    if (!BeforeBoot(rt) || !name || !*name || !fn || arity > LF_QUERY_MAX_ARGS || (arity && !kinds) ||
        !returnKind || returnKind > LF_QUERY_BOOL || nullable > 1 || deterministicAllowed > 1 ||
        (rt->Config.DeterministicExecution && !deterministicAllowed))
        return -1;
    for (uint8_t i = 0; i < arity; ++i)
        if (!kinds[i] || kinds[i] > LF_QUERY_BOOL)
            return -1;
    constexpr const char* types[] = {"nil", "number", "vector", "number", "boolean"};
    auto& query = rt->Queries.emplace_back();
    query.Owner = rt;
    query.Name = name;
    query.Fn = fn;
    query.Data = userData;
    query.Arity = arity;
    query.Return = returnKind;
    query.Nullable = nullable != 0;
    query.Signature = "(";
    for (uint8_t i = 0; i < arity; ++i)
    {
        query.Kinds[i] = kinds[i];
        if (i)
            query.Signature += ", ";
        query.Signature += types[kinds[i]];
    }
    query.Signature += ") -> ";
    query.Signature += types[returnKind];
    if (nullable)
        query.Signature += "?";
    query.Meta = {query.Name.c_str(), query.Signature.c_str(), InvokeHostQuery, &query, deterministicAllowed != 0};
    if (rt->Runtime.RegisterQueryProvider(&query))
        return 0;
    rt->Queries.pop_back();
    return -1;
}

int32_t lf_runtime_hot_reload(LfRuntime* rt, const char* const* modules, uint32_t count, LfHotReloadResultC* out)
{
    if (!Idle(rt) || !out || !modules || !count || count > 65535)
        return -1;
    const RuntimeCall call(*rt);
    *out = {};
    std::vector<std::string_view> paths;
    paths.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!modules[i] || !*modules[i])
            return -1;
        paths.emplace_back(modules[i]);
    }
    lf::HotReloadResult result;
    out->Status = static_cast<uint32_t>(rt->Runtime.HotReload(paths, result));
    out->ReloadedCount = static_cast<uint32_t>(result.ReloadedModules.size());
    out->MigratedEntities = result.MigratedEntities;
    if (!result.Diagnostics.empty())
        std::snprintf(out->Diagnostic, sizeof(out->Diagnostic), "%s", result.Diagnostics.front().c_str());
    return 0;
}

int32_t lf_runtime_configure_deterministic_sim(LfRuntime* rt, uint8_t enabled)
{
    if (!BeforeBoot(rt) || enabled > 1 || (enabled && !rt->Config.DeterministicExecution))
        return -1;
    rt->EnableSim = enabled != 0;
    return 0;
}

int32_t lf_runtime_register_action(LfRuntime* rt, const char* name, uint8_t id, uint32_t durationMs)
{
    if (!BeforeBoot(rt) || !name || !*name || !id || rt->UsedActionId[id] || !durationMs ||
        !rt->Catalog.Register({rt->Runtime.InternName(name), id, durationMs}, name))
        return -1;
    rt->UsedActionId[id] = true;
    rt->HasCatalog = true;
    return 0;
}

uint64_t lf_runtime_get_action_catalog_hash(const LfRuntime* rt)
{
    return CanEnter(rt) ? rt->Catalog.ComputeHash() : 0;
}

LfHandle lf_entity_create_seeded(LfRuntime* rt, uint8_t hostType, LfNameId script, uint32_t flags,
    uint64_t hostUserData, uint32_t seed)
{
    if (!CanEnter(rt))
        return 0;
    const RuntimeCall call(*rt);
    return rt->Runtime.CreateEntity(static_cast<lf::HostType>(hostType), script, flags, hostUserData, seed).Raw;
}

int32_t lf_runtime_set_position_fixed(LfRuntime* rt, LfHandle h, int64_t x, int64_t y, int64_t z)
{
    if (!Idle(rt) || !rt->Runtime.GetHandleRegistry().IsValidExact({h}))
        return -1;
    auto* sim = rt->Runtime.GetDeterministicSim();
    return sim && sim->SetPosition(lf::Handle{h}.GetEntityId(), {{x}, {y}, {z}}) ? 0 : -1;
}

int32_t lf_runtime_get_position_fixed(const LfRuntime* rt, LfHandle h, int64_t* x, int64_t* y, int64_t* z)
{
    if (!Idle(rt) || !x || !y || !z || !rt->Runtime.GetHandleRegistry().IsValidExact({h}))
        return -1;
    const auto* sim = rt->Runtime.GetDeterministicSim();
    lf::FixedVec3 position;
    if (!sim || !sim->GetPosition(lf::Handle{h}.GetEntityId(), position))
        return -1;
    *x = position.X.Raw;
    *y = position.Y.Raw;
    *z = position.Z.Raw;
    return 0;
}

uint64_t lf_get_runtime_features(void)
{
    return LF_FEATURE_POLICY | LF_FEATURE_RESOURCE_STATS | LF_FEATURE_TYPED_VFS | LF_FEATURE_MULTI_RUNTIME |
        LF_FEATURE_QUEUE_CONFIG | LF_FEATURE_NATIVE_MEMORY_STATS | LF_FEATURE_PERFORMANCE_CONFIG;
}

int32_t lf_runtime_set_performance_config(LfRuntime* rt, const LfRuntimePerformanceConfigC* v)
{
    if (!BeforeBoot(rt) || !v || v->Size < sizeof(*v) || v->Version != 1 || v->GarbageCollection > LF_GC_FIXED)
        return -1;
    const lf::RuntimePerformanceConfig policy{static_cast<lf::GCMode>(v->GarbageCollection), v->WatchdogClockInterval};
    if (!policy.IsValid()) return -1;
    rt->Performance = policy;
    return 0;
}

int32_t lf_runtime_set_queue_config(LfRuntime* rt, const LfRuntimeQueueConfigC* v)
{
    if (!BeforeBoot(rt) || !v || v->Size < sizeof(*v) || v->Version != 1 || v->EnableWorkerStaging > 1)
        return -1;
    const lf::RuntimeQueueConfig queues{v->ControlCapacity, v->EnableWorkerStaging != 0,
        v->StagingShardCount, v->StagingRecordsPerShard};
    if (!queues.IsValid()) return -1;
    rt->Queues = queues;
    return 0;
}

int32_t lf_runtime_get_native_memory_stats(const LfRuntime* rt, LfRuntimeNativeMemoryStatsC* output)
{
    if (!Idle(rt) || !output || output->Size < sizeof(*output) || output->Version != 1) return -1;
    const auto stats = rt->Runtime.GetNativeMemoryStats();
    output->InboundBufferBytes = stats.InboundBufferBytes;
    output->OutboundBufferBytes = stats.OutboundBufferBytes;
    output->ControlQueueBytes = stats.ControlQueueBytes;
    output->WorkerShardBytes = stats.WorkerShardBytes;
    output->WorkerRecordBytes = stats.WorkerRecordBytes;
    output->WorkerPayloadBytes = stats.WorkerPayloadBytes;
    output->HandleRegistryBytes = stats.HandleRegistryBytes;
    output->ReservedBytes = stats.ReservedBytes;
    output->VMBytes = stats.VMBytes;
    return 0;
}

int32_t lf_runtime_set_limits(LfRuntime* rt, const LfRuntimeLimitsC* v)
{
    if (!BeforeBoot(rt) || !v || v->Size < sizeof(*v) || v->Version != 1) return -1;
    if (v->MaxInternedNames && rt->Runtime.GetNameTable().Count() > v->MaxInternedNames) return -1;
    auto candidate = rt->Policy;
    candidate.Limits = {v->MaxExecutionSafepoints, v->MaxModuleBytes, v->MaxLoadedModules, v->MaxRequireDepth,
        v->MaxEntities, v->MaxQueriesPerStep, v->MaxOutboundMessagesPerStep, v->MaxInboundMessagesPerStep, v->MaxInternedNames};
    if (!rt->Runtime.SetPolicy(candidate)) return -1;
    rt->Policy.Limits = candidate.Limits;
    return 0;
}

int32_t lf_runtime_set_policy_options(LfRuntime* rt, uint64_t hash, uint8_t external)
{
    if (!BeforeBoot(rt) || external > 1) return -1;
    rt->Policy.RulesHash = hash;
    rt->Policy.ExternalLockstep = external != 0;
    return 0;
}

int32_t lf_runtime_set_script_reader(LfRuntime* rt, LfVfsReadFn fn)
{
    if (!BeforeBoot(rt) || !fn) return -1;
    rt->ExtendedReader = fn;
    return 0;
}

int32_t lf_runtime_set_script_load_policy(LfRuntime* rt, uint8_t mode)
{
    if (!BeforeBoot(rt) || mode > LF_LOAD_PREFER_VERIFIED_BYTECODE) return -1;
    rt->Policy.Load = static_cast<lf::ScriptLoadPolicy>(mode);
    return 0;
}

int32_t lf_runtime_set_script_validator(LfRuntime* rt, LfScriptValidatorFn fn)
{
    if (!BeforeBoot(rt)) return -1;
    rt->ScriptFn = fn;
    return 0;
}

namespace
{
bool CopyRules(std::vector<std::string>& out, const char* const* rules, uint32_t count)
{
    if (count && !rules) return false;
    for (uint32_t i = 0; i < count; ++i)
        if (!rules[i] || !*rules[i]) return false;
    out.clear();
    for (uint32_t i = 0; i < count; ++i) out.emplace_back(rules[i]);
    return true;
}
}

int32_t lf_runtime_set_module_policy(LfRuntime* rt, const char* const* rules, uint32_t count,
    uint8_t restrictModules, LfModulePolicyFn fn)
{
    if (!BeforeBoot(rt) || restrictModules > 1 || (count && !rules)) return -1;
    for (uint32_t i = 0; i < count; ++i)
        if (!rules[i] || rules[i][0] != '@' || !std::strchr(rules[i], '/') || std::strstr(rules[i], "..")) return -1;
    if (!CopyRules(rt->ModuleRules, rules, count)) return -1;
    rt->Policy.RestrictModules = restrictModules != 0;
    rt->ModuleFn = fn;
    return 0;
}

int32_t lf_runtime_set_query_allowlist(LfRuntime* rt, const char* const* rules, uint32_t count)
{
    if (!BeforeBoot(rt) || !CopyRules(rt->QueryRules, rules, count)) return -1;
    rt->Policy.RestrictQueries = true;
    return 0;
}

int32_t lf_runtime_set_intent_allowlist(LfRuntime* rt, const uint16_t* rules, uint32_t count)
{
    if (!BeforeBoot(rt) || (count && !rules)) return -1;
    rt->IntentRules.clear();
    if (count) rt->IntentRules.assign(rules, rules + count);
    rt->Policy.RestrictIntents = true;
    return 0;
}

int32_t lf_runtime_set_intent_authorizer(LfRuntime* rt, LfIntentAuthorizerFn fn)
{
    if (!BeforeBoot(rt)) return -1;
    rt->IntentFn = fn;
    return 0;
}

uint64_t lf_runtime_get_policy_hash(const LfRuntime* rt)
{
    return CanEnter(rt) && !rt->CallDepth ? rt->Runtime.GetPolicyHash() : 0;
}

int32_t lf_runtime_get_resource_stats(const LfRuntime* rt, LfRuntimeResourceStatsC* output)
{
    if (!CanEnter(rt) || rt->CallDepth || !output || output->Size < sizeof(*output) ||
        output->Version != 1) return -1;
    static_assert(LF_RESOURCE_COUNT == static_cast<int>(lf::Resource::Count));
    const auto& stats = rt->Runtime.GetResourceStats();
    for (size_t i = 0; i < stats.Usage.size(); ++i)
    {
        const auto& v = stats.Usage[i];
        output->Usage[i] = {v.Current, v.Peak, v.Rejections, v.FirstFrame, 0};
    }
    output->ModuleDenials = stats.ModuleDenials;
    output->ScriptDenials = stats.ScriptDenials;
    output->IntentDenials = stats.IntentDenials;
    return 0;
}

int32_t lf_runtime_get_fault_info(const LfRuntime* rt, LfRuntimeFaultInfoC* output)
{
    if (!CanEnter(rt) || rt->CallDepth || rt->Borrowed || !output || output->Size < sizeof(*output) ||
        output->Version != 1) return -1;
    const auto& f = rt->Runtime.GetFaultInfo();
    output->RuntimeId = f.RuntimeId;
    output->EntityId = f.EntityId;
    output->Usage = f.Usage;
    output->FrameIndex = f.FrameIndex;
    output->Kind = static_cast<uint32_t>(f.Kind);
    output->Phase = static_cast<uint32_t>(f.Phase);
    output->Limit = static_cast<uint32_t>(f.Limit);
    std::memcpy(output->Module, f.Module, sizeof(f.Module));
    std::memcpy(output->Text, f.Text, sizeof(f.Text));
    return 0;
}

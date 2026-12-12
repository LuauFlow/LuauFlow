// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#include "luauflow/c_api.h"

#include "luauflow/generated/CoreDeterminism.buffer.gen.hpp"
#include "luauflow/generated/CorePresentation.buffer.gen.hpp"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"
#include "luauflow/runtime.hpp"

#include <new>
#include <utility>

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
    LfOutboundCallback StepCallback = nullptr;
    void* StepCallbackData = nullptr;
    bool SchemasRegistered = false;
    mutable lf::Runtime Runtime;
};

namespace
{
struct RuntimeCall
{
    explicit RuntimeCall(const LfRuntime& runtime) : Runtime(runtime) { ++Runtime.CallDepth; }
    ~RuntimeCall() { --Runtime.CallDepth; }
    const LfRuntime& Runtime;
};

const LfRuntimeConfigC& ConfigOf(void* userData) { return static_cast<LfRuntime*>(userData)->Config; }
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
    if (rt && rt->CallDepth == 0)
    {
        ++rt->CallDepth;
        delete rt;
    }
}

int32_t lf_runtime_register_script_root(LfRuntime* rt, const char* alias, const char* baseDir)
{
    return rt && alias && baseDir && rt->Runtime.RegisterScriptRoot(alias, baseDir) ? 0 : -1;
}

int32_t lf_runtime_register_deterministic_script_validator(LfRuntime* rt, LfDeterministicScriptValidatorFn validator,
    void* userData)
{
    if (!rt || !validator || !rt->Runtime.RegisterDeterministicScriptValidator(
        [](void* context, const char* path, const char* source, size_t size) {
            const auto& runtime = *static_cast<LfRuntime*>(context);
            return runtime.ValidateScript(runtime.ValidatorData, path, source, size) != 0;
        }, rt))
        return -1;
    rt->ValidateScript = validator;
    rt->ValidatorData = userData;
    return 0;
}

int32_t lf_runtime_configure_watchdogs(LfRuntime* rt, uint32_t bootMs, uint32_t hotReloadMs, uint32_t firstStepMs)
{
    if (!rt || rt->Owner != std::this_thread::get_id() || rt->CallDepth != 0 ||
        (rt->Runtime.GetState() != lf::RuntimeState::Uninitialized && rt->Runtime.GetState() != lf::RuntimeState::Faulted))
        return -1;
    rt->Watchdogs = LfRuntime::WatchdogOverrides{bootMs, hotReloadMs, firstStepMs};
    return 0;
}

int32_t lf_runtime_configure_determinism(LfRuntime* rt, uint64_t matchSeed, uint64_t maxInstructions)
{
    if (!rt || rt->CallDepth != 0 || (rt->Runtime.GetState() != lf::RuntimeState::Uninitialized &&
        rt->Runtime.GetState() != lf::RuntimeState::Faulted))
        return -1;
    rt->MatchSeed = matchSeed;
    rt->MaxDeterministicInstructions = maxInstructions;
    return 0;
}

int32_t lf_runtime_register_deterministic_manifest(LfRuntime* rt, const char* manifestText, size_t size)
{
    if (!rt || !manifestText || rt->CallDepth != 0)
        return -1;
    const RuntimeCall call(*rt);
    return rt->Runtime.RegisterDeterministicManifest({manifestText, size}) ? 0 : -1;
}

int32_t lf_runtime_register_core_schemas(LfRuntime* rt, uint32_t optionalSchemas)
{
    constexpr uint32_t knownMask = LF_CORE_SCHEMA_PRESENTATION | LF_CORE_SCHEMA_REALTIME | LF_CORE_SCHEMA_DETERMINISM;
    if (!rt || rt->SchemasRegistered || (optionalSchemas & ~knownMask) ||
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
    if (!rt)
        return -1;
    const RuntimeCall call(*rt);
    const auto& c = rt->Config;
    lf::RuntimeConfig config;
    config.UserData = rt;
    config.EntryModule = c.EntryModule;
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
    config.MatchSeed = rt->MatchSeed;
    config.MaxDeterministicInstructions = rt->MaxDeterministicInstructions;
    config.EnableNumericEval = rt->EnableNumericEval;
    config.NumericFormulaSafepointBudget = rt->NumericFormulaSafepointBudget;
    config.MaxNumericFormulaSourceBytes = rt->MaxNumericFormulaSourceBytes;
    if (c.Alloc)
        config.Alloc = [](void* ud, void* ptr, size_t oldSize, size_t newSize) {
            const auto& host = ConfigOf(ud);
            return host.Alloc(host.UserData, ptr, oldSize, newSize);
        };
    if (c.ReadScript)
        config.ReadScript = [](void* ud, const char* path, uint8_t** data, size_t* size,
                                bool* bytecode, lf::VfsFreeFn* release) {
            auto& runtime = *static_cast<LfRuntime*>(ud);
            const auto& host = runtime.Config;
            uint8_t isBytecode = static_cast<uint8_t>(*bytecode);
            runtime.ReleaseScript = nullptr;
            const bool found = host.ReadScript(host.UserData, path, data, size, &isBytecode, &runtime.ReleaseScript) != 0;
            *bytecode = isBytecode != 0;
            if (runtime.ReleaseScript)
                *release = [](void* context, uint8_t* bytes) {
                    auto& owner = *static_cast<LfRuntime*>(context);
                    std::exchange(owner.ReleaseScript, nullptr)(owner.Config.UserData, bytes);
                };
            return found;
        };
    if (c.Log)
        config.Log = [](void* ud, lf::LogLevel level, const char* message) {
            const auto& host = ConfigOf(ud);
            host.Log(host.UserData, static_cast<uint8_t>(level), message);
        };
    config.OnOutboundReady = [](void* ud, const uint8_t* data, uint32_t size, uint32_t count, uint32_t frame) {
        auto& runtime = *static_cast<LfRuntime*>(ud);
        if (runtime.StepCallback)
        {
            const LfBufferSlice slice{data, size, runtime.Runtime.GetOutboundCapacity(), count};
            runtime.StepCallback(runtime.StepCallbackData, &slice, frame);
        }
        const auto& host = runtime.Config;
        if (host.OnOutboundReady)
            host.OnOutboundReady(host.UserData, data, size, count, frame);
    };
    return rt->Runtime.Boot(config) ? 0 : -1;
}

int32_t lf_runtime_configure_numeric_eval(LfRuntime* rt, uint8_t enabled, uint32_t defaultSafepointBudget,
    uint32_t maxSourceBytes)
{
    if (!rt || enabled > 1 || (enabled && (!defaultSafepointBudget || !maxSourceBytes)))
        return LF_NUMERIC_INVALID_ARGUMENT;
    if (rt->Owner != std::this_thread::get_id() || rt->CallDepth != 0 ||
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
    if (rt->Owner != std::this_thread::get_id() || rt->CallDepth != 0)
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
    if (rt->Owner != std::this_thread::get_id())
        return LF_NUMERIC_INVALID_STATE;
    const RuntimeCall call(*rt);
    return static_cast<int32_t>(rt->Runtime.EvaluateNumeric(
        {handle.RuntimeId, handle.FormulaIndex, handle.Generation}, {inputs, inputCount}, *outResult));
}

int32_t lf_runtime_begin_step(LfRuntime* rt, double dt, uint32_t frameIndex)
{
    if (!rt)
        return -1;
    const RuntimeCall call(*rt);
    return static_cast<int32_t>(rt->Runtime.BeginStep(dt, frameIndex).Status);
}

int32_t lf_outbound_view(const LfRuntime* rt, LfBufferSlice* outSlice)
{
    if (!outSlice)
        return -1;
    *outSlice = {};
    if (!rt)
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
    if (!rt)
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
    if (rt)
    {
        const RuntimeCall call(*rt);
        rt->Runtime.EndStep();
    }
}

int32_t lf_runtime_step_with_callback(LfRuntime* rt, double dt, uint32_t frameIndex,
    LfOutboundCallback cb, void* userData)
{
    if (!rt || !cb)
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
    return rt && outHash && rt->Runtime.GetFrameHash(frameIndex, *outHash) ? 0 : -1;
}

int32_t lf_runtime_get_global_rng_state(const LfRuntime* rt, uint64_t outState[4])
{
    lf::det::RngState state;
    if (!rt || !outState || !rt->Runtime.GetGlobalRngState(state))
        return -1;
    std::memcpy(outState, state.data(), sizeof(state));
    return 0;
}

int32_t lf_runtime_set_global_rng_state(LfRuntime* rt, const uint64_t words[4])
{
    if (!rt || !words)
        return -1;
    lf::det::RngState state;
    std::memcpy(state.data(), words, sizeof(state));
    return rt->Runtime.SetGlobalRngState(state) ? 0 : -1;
}

int32_t lf_runtime_get_entity_rng_state(const LfRuntime* rt, uint64_t entityId, uint64_t outState[4])
{
    lf::det::RngState state;
    if (!rt || !outState || !rt->Runtime.GetEntityRngState(entityId, state))
        return -1;
    std::memcpy(outState, state.data(), sizeof(state));
    return 0;
}

int32_t lf_runtime_set_entity_rng_state(LfRuntime* rt, uint64_t entityId, const uint64_t words[4])
{
    if (!rt || !words)
        return -1;
    lf::det::RngState state;
    std::memcpy(state.data(), words, sizeof(state));
    return rt->Runtime.SetEntityRngState(entityId, state) ? 0 : -1;
}

LfHandle lf_entity_create(LfRuntime* rt, uint8_t hostType, LfNameId script, uint32_t spawnFlags, uint64_t hostUserData)
{
    if (!rt)
        return 0;
    const RuntimeCall call(*rt);
    return rt->Runtime.CreateEntity(static_cast<lf::HostType>(hostType), script, spawnFlags, hostUserData).Raw;
}

void lf_entity_destroy(LfRuntime* rt, LfHandle h, uint8_t reason)
{
    if (rt)
    {
        const RuntimeCall call(*rt);
        rt->Runtime.DestroyEntity({h}, reason);
    }
}

LfNameId lf_intern_name(LfRuntime* rt, const char* utf8Name)
{
    return rt && utf8Name ? rt->Runtime.InternName(utf8Name) : 0;
}

int32_t lf_inbound_write_raw(LfRuntime* rt, uint16_t msgId, LfHandle target, const void* payload, uint16_t size)
{
    return lf_inbound_write_raw_with_producer(rt, msgId, target, payload, size, 0, 0);
}

int32_t lf_inbound_write_raw_with_producer(LfRuntime* rt, uint16_t msgId, LfHandle target, const void* payload,
    uint16_t size, uint64_t producerId, uint32_t localSeq)
{
    if (!rt)
        return -1;
    const RuntimeCall call(*rt);
    return StatusCode(rt->Runtime.WriteInboundRaw(msgId, {target}, payload, size, {producerId, localSeq}));
}

int32_t lf_submit_action_done(LfRuntime* rt, const LfActionTicketC* ticket, uint8_t actionResult)
{
    if (!rt || !ticket)
        return -1;
    const RuntimeCall call(*rt);
    return StatusCode(rt->Runtime.SubmitActionDone(
        {ticket->RuntimeId, {ticket->Handle}, ticket->Token, ticket->StartEpoch, ticket->Reserved},
        static_cast<lf::gen::Core::ActionResult>(actionResult)));
}

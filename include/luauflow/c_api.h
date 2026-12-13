// Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "luauflow/export.hpp"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LfRuntime LfRuntime;
typedef uint64_t LfHandle;
typedef uint32_t LfNameId;

typedef void* (*LfAllocFn)(void*, void*, size_t, size_t);
typedef void (*LfVfsFreeFn)(void*, uint8_t*);
typedef int32_t (*LfVfsReadFn)(void*, const char*, uint8_t**, size_t*, uint8_t*, LfVfsFreeFn*);
typedef void (*LfLogFn)(void*, uint8_t, const char*);
typedef void (*LfOutboundObserverFn)(void*, const uint8_t*, uint32_t, uint32_t, uint32_t);
typedef int32_t (*LfDeterministicScriptValidatorFn)(void*, const char*, const char*, size_t);

typedef struct LfRuntimeConfigC
{
    LfAllocFn Alloc;
    LfVfsReadFn ReadScript;
    LfLogFn Log;
    LfOutboundObserverFn OnOutboundReady;
    void* UserData;
    const char* EntryModule;
    uint32_t InitialInboundBytes;
    uint32_t InitialOutboundBytes;
    uint32_t MaxBufferBytes;
    uint32_t MaxVMMemoryMB;
    uint32_t GCStepBudgetKB;
    uint32_t WatchdogMs;
    uint8_t EnableNativeCodegen;
    uint8_t DeterministicExecution;
} LfRuntimeConfigC;

typedef struct LfActionTicketC
{
    uint64_t RuntimeId;
    LfHandle Handle;
    uint32_t Token;
    uint16_t StartEpoch;
    uint16_t Reserved;
} LfActionTicketC;

typedef struct LfBufferSlice
{
    const uint8_t* Data;
    uint32_t Size;
    uint32_t Capacity;
    uint32_t MessageCount;
} LfBufferSlice;

typedef void (*LfOutboundCallback)(void* userData, const LfBufferSlice* slice, uint32_t frameIndex);

enum
{
    LF_TICKET_OK = 0,
    LF_TICKET_NO_TICKET_VALID = 1,
    LF_TICKET_DUPLICATE_SKIP = 2,
    LF_TICKET_INVALID = -1
};

enum
{
    LF_CORE_SCHEMA_PRESENTATION = 1,
    LF_CORE_SCHEMA_REALTIME = 2,
    LF_CORE_SCHEMA_DETERMINISM = 4
};

/* ABI 1: cdecl, 64-bit pointers, UTF-8 strings. All calls on an instance
 * (including reads) are owner-only. Host callbacks cannot re-enter it. */
enum
{
    LF_ABI_VERSION = 1,
    LF_HOST_TYPE_OBJECT = 1, LF_HOST_TYPE_ECS = 2, LF_HOST_TYPE_VIRTUAL = 3,
    LF_STATE_UNINITIALIZED = 0, LF_STATE_BOOTING = 1, LF_STATE_RUNNING = 2,
    LF_STATE_DEBUG_PAUSED = 3, LF_STATE_FAULTED = 4, LF_STATE_INVALID = 255,
    LF_DESTROY_OK = 0, LF_DESTROY_INVALID = -1, LF_DESTROY_BUSY = -2, LF_DESTROY_FAILED = -3,
    LF_QUERY_NIL = 0, LF_QUERY_NUMBER = 1, LF_QUERY_VEC3 = 2, LF_QUERY_ENTITY = 3, LF_QUERY_BOOL = 4,
    LF_QUERY_MAX_ARGS = 16
};

typedef struct LfQueryArgC
{
    uint8_t Kind;
    uint8_t Reserved[7];
    union
    {
        double Number;
        uint64_t EntityId;
        float Vec3[3];
        uint8_t Boolean;
    } Value;
} LfQueryArgC;
typedef LfQueryArgC LfQueryResultC;
typedef int32_t (*LfQueryFn)(void*, const LfQueryArgC*, uint32_t, LfQueryResultC*);

typedef struct LfHotReloadResultC
{
    uint32_t Status;
    uint32_t ReloadedCount;
    uint64_t MigratedEntities;
    char Diagnostic[256];
} LfHotReloadResultC;

/* Optional ABI 1 extension. Read a copy on the owner thread outside Step.
   NativeStepNanoseconds is the last closed step, not a cumulative counter. */
typedef struct LfRuntimeStatsC
{
    uint64_t VMBytes;
    uint64_t PeakVMBytes;
    uint64_t AllocatedBytes;
    uint64_t AllocationFailures;
    uint64_t GCNanoseconds;
    uint64_t OverflowCount;
    uint64_t GhostDrops;
    uint64_t NativeStepNanoseconds;
    uint32_t FrameIndex;
    uint32_t Reserved;
} LfRuntimeStatsC;

LF_C_API int32_t lf_runtime_get_stats(const LfRuntime* runtime, LfRuntimeStatsC* output, uint32_t outputSize);
LF_C_API uint32_t lf_get_abi_version(void);
LF_C_API uint64_t lf_runtime_get_id(const LfRuntime* rt);
LF_C_API uint8_t lf_runtime_get_state(const LfRuntime* rt);
LF_C_API int32_t lf_runtime_finalize_schemas(LfRuntime* rt, uint64_t* hash);
LF_C_API int32_t lf_runtime_fault_external(LfRuntime* rt, const char* reason);
LF_C_API int32_t lf_entity_try_destroy(LfRuntime* rt, LfHandle handle, uint8_t reason);
LF_C_API int32_t lf_handle_resolve_by_id(const LfRuntime* rt, uint64_t entityId, LfHandle* result);
/* Callback argument storage is borrowed. Return zero on success. Only nullable queries may return Nil. */
LF_C_API int32_t lf_runtime_register_query(LfRuntime* rt, const char* name, LfQueryFn fn, void* userData,
    const uint8_t* argKinds, uint8_t arity, uint8_t returnKind, uint8_t nullable, uint8_t deterministicAllowed);
LF_C_API int32_t lf_runtime_hot_reload(LfRuntime* rt, const char* const* modules, uint32_t count, LfHotReloadResultC* out);
LF_C_API int32_t lf_runtime_configure_deterministic_sim(LfRuntime* rt, uint8_t enabled);
LF_C_API int32_t lf_runtime_register_action(LfRuntime* rt, const char* name, uint8_t id, uint32_t durationMs);
LF_C_API uint64_t lf_runtime_get_action_catalog_hash(const LfRuntime* rt);
LF_C_API LfHandle lf_entity_create_seeded(LfRuntime* rt, uint8_t hostType, LfNameId script, uint32_t spawnFlags,
    uint64_t hostUserData, uint32_t seed);
/* Requires Idle and an exact live handle. Coordinates are raw fixed values, scale 10000. */
LF_C_API int32_t lf_runtime_set_position_fixed(LfRuntime* rt, LfHandle h, int64_t x, int64_t y, int64_t z);
LF_C_API int32_t lf_runtime_get_position_fixed(const LfRuntime* rt, LfHandle h, int64_t* x, int64_t* y, int64_t* z);

/* Fill the configuration with C++ runtime defaults before overriding fields. */
LF_C_API void lf_runtime_config_init(LfRuntimeConfigC* cfg);
LF_C_API LfRuntime* lf_runtime_create(const LfRuntimeConfigC* cfg);
/* Rejected during reverse callbacks or an open borrow. Call again after EndStep. */
LF_C_API void lf_runtime_destroy(LfRuntime* rt);
LF_C_API int32_t lf_runtime_register_script_root(LfRuntime* rt, const char* alias, const char* baseDir);
/* Return nonzero only when the exact source satisfies the deterministic AST policy. */
LF_C_API int32_t lf_runtime_register_deterministic_script_validator(LfRuntime* rt,
    LfDeterministicScriptValidatorFn validator, void* userData);
/* Before boot or after a fault. Zero disables that phase. WatchdogMs=0 disables all phases. */
LF_C_API int32_t lf_runtime_configure_watchdogs(LfRuntime* rt, uint32_t bootMs, uint32_t hotReloadMs, uint32_t firstStepMs);
/* Configure before Boot. A zero budget disables the deterministic interrupt limit. */
LF_C_API int32_t lf_runtime_configure_determinism(LfRuntime* rt, uint64_t matchSeed, uint64_t maxInstructions);
LF_C_API int32_t lf_runtime_register_deterministic_manifest(LfRuntime* rt, const char* manifestText, size_t size);
/* Always registers Core. Pass zero for Core alone. Call once before Boot. */
LF_C_API int32_t lf_runtime_register_core_schemas(LfRuntime* rt, uint32_t optionalSchemas);
LF_C_API int32_t lf_runtime_boot(LfRuntime* rt);

typedef struct LfNumericFormulaHandle
{
    uint64_t RuntimeId;
    uint32_t FormulaIndex;
    uint32_t Generation;
} LfNumericFormulaHandle;

enum
{
    LF_NUMERIC_OK = 0,
    LF_NUMERIC_DISABLED = -1,
    LF_NUMERIC_INVALID_STATE = -2,
    LF_NUMERIC_BUSY = -3,
    LF_NUMERIC_INVALID_HANDLE = -4,
    LF_NUMERIC_INVALID_ARGUMENT = -5,
    LF_NUMERIC_BUDGET_EXCEEDED = -6,
    LF_NUMERIC_SCRIPT_ERROR = -7,
    LF_NUMERIC_INVALID_RETURN = -8,
    LF_NUMERIC_OUT_OF_MEMORY = -9,
};

// Configure and register before Boot. A zero registration budget uses the configured default.
LF_C_API int32_t lf_runtime_configure_numeric_eval(LfRuntime* rt, uint8_t enabled,
    uint32_t defaultSafepointBudget, uint32_t maxSourceBytes);
LF_C_API int32_t lf_runtime_register_numeric_formula(LfRuntime* rt, const char* virtualPath,
    uint32_t arity, uint32_t safepointBudget, LfNumericFormulaHandle* outHandle);
// Owner thread, Idle or Dispatching only. Writes outResult only on success.
LF_C_API int32_t lf_runtime_evaluate_numeric(LfRuntime* rt, LfNumericFormulaHandle handle,
    const double* inputs, uint32_t inputCount, double* outResult);

/* Zero indicates success. The view and its tickets are available until EndStep.
 * The bytes retain their wire layout. Outbound handles contain a 48-bit EntityId.
 */
LF_C_API int32_t lf_runtime_begin_step(LfRuntime* rt, double dt, uint32_t frameIndex);
LF_C_API int32_t lf_outbound_view(const LfRuntime* rt, LfBufferSlice* outSlice);
/* LF_TICKET_OK hands the command to the caller for execution and completion. */
LF_C_API int32_t lf_acquire_action_ticket(const LfRuntime* rt, uint32_t outboundMsgIndex, LfActionTicketC* outTicket);
LF_C_API void lf_runtime_end_step(LfRuntime* rt);
// The borrowed callback runs in Dispatching and may evaluate a numeric formula.
LF_C_API int32_t lf_runtime_step_with_callback(LfRuntime* rt, double dt, uint32_t frameIndex,
    LfOutboundCallback cb, void* userData);

/* Return zero on success. Missing frame/state and invalid arguments return -1. */
LF_C_API int32_t lf_runtime_get_frame_hash(const LfRuntime* rt, uint32_t frameIndex, uint64_t* outHash);
LF_C_API int32_t lf_runtime_get_global_rng_state(const LfRuntime* rt, uint64_t outState[4]);
LF_C_API int32_t lf_runtime_set_global_rng_state(LfRuntime* rt, const uint64_t state[4]);
LF_C_API int32_t lf_runtime_get_entity_rng_state(const LfRuntime* rt, uint64_t entityId, uint64_t outState[4]);
LF_C_API int32_t lf_runtime_set_entity_rng_state(LfRuntime* rt, uint64_t entityId, const uint64_t state[4]);

LF_C_API LfHandle lf_entity_create(LfRuntime* rt, uint8_t hostType, LfNameId script, uint32_t spawnFlags,
    uint64_t hostUserData);
LF_C_API void lf_entity_destroy(LfRuntime* rt, LfHandle h, uint8_t reason);
LF_C_API LfNameId lf_intern_name(LfRuntime* rt, const char* utf8Name);
/* ActionDone (0x0010) must be submitted with its ticket. */
LF_C_API int32_t lf_inbound_write_raw(LfRuntime* rt, uint16_t msgId, LfHandle target, const void* payload, uint16_t size);
LF_C_API int32_t lf_inbound_write_raw_with_producer(LfRuntime* rt, uint16_t msgId, LfHandle target,
    const void* payload, uint16_t size, uint64_t producerId, uint32_t localSeq);
LF_C_API int32_t lf_submit_action_done(LfRuntime* rt, const LfActionTicketC* ticket, uint8_t actionResult);

#ifdef __cplusplus
}
#endif

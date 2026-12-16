# 07 · Advanced Topics

**English** · [简体中文](../zh-CN/07-Advanced-Topics.md) · [Contents](../README.md)

Once you have [defined the protocols](03-Getting-Started.md#protocols), use this chapter to drive a runtime, control access and validate recordings. For engine-specific creation and component binding, see [Unreal Engine](05-UE-Integration.md#instances) or [Unity](06-Unity-Integration.md#instances).

[1 Embedding](#embedding) · [2 Formulas](#numeric) · [3 Watchdog](#watchdog) · [4 Isolation](#isolation)

[5 Identity](#identity) · [6 Modules](#modules) · [7 Intents](#intents) · [8 Scripts](#scripts)

[9 Quotas](#limits) · [10 Recovery](#recovery) · [11 Authority](#authority) · [12 Replay](#determinism)

<a name="embedding"></a>

## 7.1 Embedding Core in a custom C++ engine and using the C ABI

`LuauFlow/` has zero Unreal Engine dependencies. Link it directly via [CMake](../../CMakeLists.txt) or consume its flat C ABI ([`include/luauflow/c_api.h`](../../include/luauflow/c_api.h)) from C, Rust, or C# P/Invoke.

### Minimal C ABI Step Loop

The shared target `LuauFlowCShared` produces `luauflow.dll` or `libluauflow.so`. This fragment assumes an owner-thread function with a script reader and logger. The reader handles `@game`, `@luauflow` and `@luauflow-gen`. Compare the finalized hash to your generated combination before Boot. An implementation with a real VFS and replay is in [test_c_shared.cpp](../../tests/test_c_shared.cpp).

```c
#include "luauflow/c_api.h"

void run_frame(LfVfsReadFn read_script, LfLogFn log, uint64_t expectedSchemaHash)
{
    if (lf_get_abi_version() != 1) return;
    LfRuntimeConfigC cfg;
    lf_runtime_config_init(&cfg);
    cfg.ReadScript = read_script;
    cfg.Log = log;
    cfg.EntryModule = "@game/main";
    LfRuntime* rt = lf_runtime_create(&cfg);
    if (!rt) return;
    uint64_t hash = 0;
    if (lf_runtime_register_script_root(rt, "game", "Scripts/Game") == 0 &&
        lf_runtime_register_core_schemas(rt, LF_CORE_SCHEMA_REALTIME) == 0 &&
        lf_runtime_finalize_schemas(rt, &hash) == 0 &&
        hash == expectedSchemaHash && lf_runtime_boot(rt) == 0) {
        LfNameId script = lf_intern_name(rt, "Agent");
        LfHandle h = lf_entity_create(rt, 1, script, 0, 0);
        if (h && lf_runtime_begin_step(rt, 1.0 / 60.0, 1) == 0) {
            LfBufferSlice out;
            if (lf_outbound_view(rt, &out) == 0) {
                /* Dispatch out.Data[0..out.Size) and acquire tickets here. */
            }
            lf_runtime_end_step(rt);
        }
        if (h) lf_entity_try_destroy(rt, h, 0);
    }
    lf_runtime_destroy(rt);
}
```

Close every successful BeginStep with EndStep even on dispatch failure. Acquire tickets by message index before releasing the view. Read `lf_runtime_get_stats` only between steps on the owner thread. Query, VFS, free, validator and log callbacks cannot re-enter the Runtime.

See [policy.hpp](../../include/luauflow/policy.hpp) and the [C ABI](../../include/luauflow/c_api.h). Probe extensions with `lf_get_runtime_features` and initialize Size and Version as specified by the header. ABI 1, WireVersion 1, Handle and ticket layouts remain compatible.

<a name="numeric"></a>

## 7.2 Synchronous numeric evaluation

A non-deterministic authoritative host can evaluate a numeric formula during `Idle` or in the `Dispatching` window of `lf_runtime_step_with_callback`. Start with a configured, unbooted `rt` and substitute this for the boot step above. Supply inputs in the order and count the formula expects.

```c
LfNumericFormulaHandle damageFormula;
if (lf_runtime_configure_numeric_eval(rt, 1, 10000, 65536) == LF_NUMERIC_OK &&
    lf_runtime_register_numeric_formula(rt, "@game/Formulas/Damage.luau",
        3, 0, &damageFormula) == LF_NUMERIC_OK &&
    lf_runtime_boot(rt) == 0) {
    const double inputs[3] = { 50.0, 20.0, 30.0 };
    double result = 0.0;
    if (lf_runtime_evaluate_numeric(rt, damageFormula, inputs, 3, &result) == LF_NUMERIC_OK) {
        // Use finite numeric result
    }
}
```

The formula thread has a restricted, read-only environment and its own safepoint budget. The host supplies a fallback on failure. See [Luau scripting](04-Luau-Scripting.md) and [UE GAS integration](05-UE-Integration.md#gas).

<a name="watchdog"></a>

## 7.3 Watchdog, execution budgets and load timings

A slow cold start and an expensive first batch of entities have separate budgets. Use these `lf::RuntimeConfig` fields to change only the phase that needs more time.

| Phase | Field | Default | What the deadline covers |
| --- | --- | --- | --- |
| Boot | `BootWatchdogMs` | 2000 ms | Loading the entry module, its dependencies and the Step coroutine |
| HotReload | `HotReloadWatchdogMs` | 1000 ms | Candidate loading and transaction preparation through `prepareReload` |
| FirstStep | `FirstStepWatchdogMs` | Inherits `WatchdogMs` | The first frame that actually runs after Boot or Reboot |
| Step | `WatchdogMs` | 50 ms | Each subsequent logical frame |

`WatchdogMs = 0` disables all wall-clock limits. With a positive master setting, zero on any other field disables just that phase. Leave `FirstStepWatchdogMs` unset to inherit. Deterministic execution uses its instruction budget, and synchronous numeric evaluation has a separate safepoint budget.

One deadline spans the entire recursive `require` chain. Luau checks it at VM safepoints and the loader checks it between native operations and before accepting a load. A blocking native call must return before the loader can react. A Boot timeout leaves the runtime `Faulted`. A timed-out reload aborts before commit, preserving the live modules, blackboards and pending actions. Commit and rollback run outside the preparation deadline.

The host's frame index does not determine FirstStep. Rejected calls leave the first frame available, hot reload does not renew it, and debugger pauses preserve the remaining time. The scheduler gets one bounded recovery window to isolate a timed-out child coroutine. A timeout in the main Step coroutine faults the runtime.

**C hosts.** `LfRuntimeConfigC` keeps its existing layout and `WatchdogMs` field. To allow a 1000 ms first frame, call the following on the owner thread after creating `rt` and before `lf_runtime_boot`.

```c
int32_t status = lf_runtime_configure_watchdogs(rt, 2000, 1000, 1000);
```

Arguments are Boot, HotReload and FirstStep in milliseconds. The call returns `0` on success or `-1` on rejection. It also accepts a faulted runtime. Calls during another runtime operation are rejected. Omit the call to use all three defaults.

**C++ diagnostics.** Read `Runtime::GetBootTimings()` and `Runtime::GetHotReloadTimings()` for the latest `ModuleLoadTimings` snapshots, including failed loads. `BudgetMs` and `ElapsedMs` cover the phase. `ReadMs`, `CompileMs`, `LoadMs`, `CodegenMs` and `ExecuteMs` measure module work exclusively, subtracting nested dependencies from their parent. Phase overhead can make the total larger than the sum. Cached imports do not increase `ModuleCount`.

When `TimedOut` is true, `TimeoutModule` identifies the module active at detection, if any. Use `SlowestModule` and `SlowestModuleMs` to find the most expensive module. Check `HotReloadResult::Diagnostics` for reload failures and `Runtime::GetStats()` for the effective `FirstStepWatchdogMs` and `LastStepWatchdogMs`.

For VM safepoint accounting, see [resource limits](#limits). For engine diagnostics see the [UE editor tools](05-UE-Integration.md#tools) and [Unity development tools](06-Unity-Integration.md#tools).

<a name="isolation"></a>

## 7.4 Multiple runtimes and trust boundaries

Consider two rooms simulated in a single engine world. They can read identical script files while maintaining independent VMs, module caches, names, action catalogs, queries, clocks, budgets and fault states. Keep entities that share a blackboard or action authority in one runtime. Create another runtime when a room needs a different policy, timestep or restart schedule.

Each runtime owns a Luau VM. Scripts in one VM trust one another. Module rules control dependency visibility. Use separate runtimes for separate trust domains. Copy cross-instance events into values and deliver them at the receiver’s next legal frame boundary.

Give each instance one driver credential. The owner thread advances runtimes serially in ascending RuntimeKey order within a phase. Do not advance another runtime inside a step or reverse callback. Other instances retain their own clocks and frame numbers when one pauses or faults.

<a name="identity"></a>

## 7.5 RuntimeKey, RuntimeId, handles and ticket generations

| Identity | Use |
|---|---|
| `RuntimeKey` | Host-defined uint32 key. Zero selects the default. An unknown explicit key fails lookup. |
| `RuntimeId` | Local boot generation. It changes on reboot. Keep it out of persistent and network identities. |
| `Handle` | The low 48 bits identify an entity within its runtime. Two runtimes can produce identical handles and tokens. |
| `RuntimeEntityRef` | Pair of RuntimeId and full Handle for validating ownership across instances. |
| `ActionTicket` | Return the immutable ticket issued at dispatch. Never reconstruct a ticket from the current binding. |

A host object or ECS entity can belong to only one runtime at a time. Unbind it before creating an entity in a different runtime. `Rebind` transfers control within one runtime and advances `HostEpoch`. Under `ContinueExisting` the new owner uses the newly issued ticket. Receipts from a previous RuntimeId or epoch are stale.

<a name="modules"></a>

## 7.6 Module access and exposed capabilities

Call the helper below after registering roots and schemas and before Boot. Stop on failure. The runtime copies the lists. Keep native callback `UserData` and its owner alive for the lifetime of the callbacks.

```cpp
#include "luauflow/runtime.hpp"

bool Configure(lf::Runtime& room)
{
    const char* roots[] = {"@game/", "@luauflow/", "@luauflow-gen/"};
    lf::RuntimePolicy policy;
    policy.Load = lf::ScriptLoadPolicy::SourceOnly;
    policy.RestrictModules = true;
    policy.Modules = roots;
    policy.Limits.MaxEntities = 256;
    policy.Limits.MaxQueriesPerStep = 128;
    return room.SetPolicy(policy);
}
```

| API | Contract |
|---|---|
| `Modules` and `CheckModule` | Check canonical paths before cache lookup. Match exact modules or directories ending in `/`. Include both entry and dependencies. Scripts in a VM trust each other. |
| `Queries` and `Intents` | Set the corresponding `Restrict*` flags in C++. In C#, `null` keeps defaults and an empty list denies optional capabilities. Supply registered query names and intent message IDs. |

For an entry such as `@game/main`, the loader normalizes the request and checks `Modules` and `CheckModule` before consulting the cache or reading files. The callback sees importer, target, entry and hot-reload flags. Even cached imports go through the check. Restricting queries exposes only registered names on the list. Deterministic runtimes apply their own constraints as well.

C hosts call `lf_runtime_set_module_policy` and `lf_runtime_set_query_allowlist` before Boot. Configure the protocol set, debugger, numeric evaluation and native code generation separately at startup.

<a name="intents"></a>

## 7.7 Static intent allowlists and dynamic authorization

With `RestrictIntents` enabled, the message IDs in `Intents` select the business intents eligible for dispatch. In C use `lf_runtime_set_intent_allowlist`. Outside lockstep, optionally register `AuthorizeIntent` via `lf_runtime_set_intent_authorizer` to check individual entities or targets.

1. Core validates outbound messages and resolves the subject and payload handles. A stale subject is dropped. A live subject with a missing required target follows the action failure contract.
2. Static rules run first, then the optional callback. Read borrowed data only during that callback. A native callback returns `1` to allow, `0` to deny or a negative value for an error.
3. A denied live asynchronous action receives exactly one `Failed` result. An ordinary unticketed intent is skipped. Denied messages receive no tickets and reach neither simulation nor host. Valid `CancelAction` messages still reach the original executor.

<a name="scripts"></a>

## 7.8 Source, trusted bytecode and content validation

| `ScriptLoadPolicy` | Loading rule |
|---|---|
| `Legacy` | Retain the existing host behavior. |
| `SourceOnly` | Accept Luau source only. |
| `VerifiedBytecodeOnly` | Require bytecode verified by the trusted host. Source reload is disabled. |
| `PreferVerifiedBytecode` | Try verified bytecode first. Fall back only if the file is missing and source is permitted. |

Set `Load` and `ValidateScript` before Boot. Both verified modes require a trusted validator. C hosts use `lf_runtime_set_script_load_policy`, `lf_runtime_set_script_reader` and `lf_runtime_set_script_validator`. In C#, `ILuauFlowScriptSourceEx.Read` distinguishes `Found`, `Missing` and `Error` and identifies the content type. A read error or rejection stops the load.

Before compilation or loading, the validator inspects the canonical path, content type, bytes and load phase. The project decides which sources to trust. Deterministic AST checks, manifests and numeric formula checks still apply. Where reload is enabled, the runtime prepares candidates from source and retains live modules on failure.

### Entry reloads and entity errors

A project entry can return `require("@luauflow/boot")` directly. Read the current protocol view through `boot.modules` and look it up again after a protocol reload. This read-only property does not support `rawget`. Entry hashes must match every enabled module, just as at startup. Changing the `stepLoop` function requires a restart. Failed validation preserves the running world. The framework describes non-scalar errors by type and never calls a user-defined `__tostring` to format them.

### Registering protocols and visiting payload handles

After running BufferGen, call `Schema.register(protocol)` before loading `@luauflow/boot`. The generated `protocol.MessageNames` is a frozen array in ascending message ID order. Deterministic VMs use this array directly. If you use older generated modules, you can still supply a complete ordered list as the second argument.

C# reads action tokens through `LfMessageMeta.HasAsyncToken` and `TokenOffset`. For messages containing handles, call `meta.VisitHandles(payload, visitor, ref state)`. It validates the entire payload first, then visits fixed fields, the active oneof branch and container elements in wire order. The callback receives the byte offset, raw handle, required flag and caller-owned 64-bit state. It also runs for null optional handles. Return false to stop. Cache a static delegate to avoid closures in hot paths. Keep the underlying bytes unchanged throughout the call.

For built-in single-target messages, `LfMessageView.PayloadTarget` still provides the full handle resolved by the current instance. Native dispatch checks stale generations. Update Protocol, Runtime and generated files together. The managed host supports the built-in protocol set.

<a name="limits"></a>

## 7.9 Resource limits and runtime statistics

Configure each instance through `RuntimePolicy::Limits` or `lf_runtime_set_limits`. Zero disables each additional limit below. `MaxVMMemoryMB` and `MaxBufferBytes` retain their own settings.

| Limit | Scope and effect |
|---|---|
| `MaxExecutionSafepoints` | Counts Luau VM safepoints separately for Boot, reload and each step. Enabling it disables native code generation. Safepoint counts do not measure CPU instructions. |
| `MaxModuleBytes`, `MaxLoadedModules`, `MaxRequireDepth` | Reject loads exceeding per-module size, module count or dependency depth. The VFS should also check sizes before allocating read buffers. |
| `MaxEntities`, `MaxInternedNames` | Reject additional entities or new names. Existing names remain available. |
| `MaxQueriesPerStep` | Excess calls produce a protected script error. |
| `MaxInboundMessagesPerStep` | Reject excess business events while preserving lifecycle and reliable terminal paths. |
| `MaxOutboundMessagesPerStep` | Discard the offending frame and fault that runtime. |

Between steps, read `Runtime::GetResourceStats()`, `lf_runtime_get_resource_stats` or `TryGetResourceStats`. Inspect current use, peak use, rejections and first offending frame by resource alongside the separate module, script and intent denial counters. Standard runtime statistics provide VM memory and GC time.

### Queue capacity and native memory

Defaults reserve 65,536 control messages and 32 staging shards of 2,048 usable records each. Each enabled ring also reserves one sentinel. Configure before Boot. Size controls for lifecycle bursts independently of the business message quota. Exhausting reliable control capacity faults the runtime. An object-only world can skip all worker storage. The following examples also select a smaller control queue.

```cpp
lf::RuntimeConfig config;
config.QueueConfig = lf::RuntimeQueueConfig::ObjectOnly(1024);
```

```csharp
var options = new LuauFlowOptions(source, "@game/agent");
options.QueueConfig = LfRuntimeQueueConfig.ObjectOnly(1024);
```

To customize, set `ControlCapacity`, `EnableWorkerStaging`, `StagingShardCount` and `StagingRecordsPerShard`. Enabled capacities must be positive. The combined initial queue allocation must fit a signed 32-bit byte count. A disabled staging object rejects writes and drains successfully. Nondefault settings change the policy fingerprint used by checkpoints and replay.

UE exposes `FLuauFlowWorldConfig::QueueConfig` and `FLuauFlowQueueConfig::ObjectOnly()`. MassStandard requires shards 16 through 31. Unity accepts the same managed options. Set the Godot node's `QueueConfig` before it enters the tree. For earlier ABI 1 libraries leave the managed option null. An explicitly requested unsupported configuration throws before Boot. Native C callers check `LF_FEATURE_QUEUE_CONFIG` and `LF_FEATURE_NATIVE_MEMORY_STATS` independently, initialize Size and Version (1), then use `lf_runtime_set_queue_config` or `lf_runtime_get_native_memory_stats`.

Call `GetNativeMemoryStats()` (C++ and UE) or `TryGetNativeMemoryStats` (C#) on the owner between steps. Frame buffer capacities are already included in VMBytes after binding. WorkerRecordBytes includes sentinel slots. WorkerPayloadBytes counts retained payload capacity. ReservedBytes includes the runtime, queue objects, ticket, event, sorting, migration, dispatch and query storage. Process memory additionally includes CodeGen, allocator overhead and caches.

<a name="recovery"></a>

## 7.10 Fault isolation, reset, reboot and recovery

The scheduler can isolate a single behavior failure. If a runtime enters `Faulted`, capture the first fault with `Runtime::GetFaultInfo()`, `lf_runtime_get_fault_info` or `TryGetFaultInfo` before disposal. Record the RuntimeId, category, phase, frame, resource usage, diagnostic and any available entity or module details.

1. Stop accepting work for the affected instance and close any active buffer borrow. Process the unavailable notification once per generation.
2. Finish its workers or jobs, cancel executor work and delegates, then clear bindings, queues and tickets.
3. At a safe host boundary choose reset, reboot or disposal. C++ can call `Runtime::Reboot()`. A C host can destroy and recreate with the same configuration. Managed `Reboot()` retains the driver credential. Rebind entities using the new RuntimeId after successful boot.

<a name="authority"></a>

## 7.11 Network execution and action completion authority

Choose separately which nodes run the VM, who creates logical entities, who advances frames, whether execution is deterministic and who owns completion. Assign each action a single completion owner. The project transports and synchronizes inputs.

| Authority | Source of the terminal result |
|---|---|
| `HostExecutor` | The executor submits the result with its ticket. Deterministic execution excludes this option. |
| `ProjectSimulation` | Project simulation decides the outcome. Presentation consumes commands. |
| `CoreDeterministicSim` | Core produces results from fixed-point movement and the action catalog. |

Check the asynchronous token and then whether the host holds a ticket. Unticketed messages may be controls or simulation-owned actions. A local presentation failure cannot settle a simulation-owned action. See [UE execution presets](05-UE-Integration.md#network) and [Unity tickets and receipts](06-Unity-Integration.md#receipts).

<a name="determinism"></a>

## 7.12 Deterministic simulation, PolicyHash and cross-platform replay

For lockstep, set `cfg.DeterministicExecution = 1` and disable native code generation before creating the Runtime. Select a deterministic entry module. Replace Realtime with `LF_CORE_SCHEMA_DETERMINISM | LF_CORE_SCHEMA_PRESENTATION` and use the corresponding expected hash. Before Boot set the seed and instruction budget with `lf_runtime_configure_determinism`, enable `lf_runtime_configure_deterministic_sim` and register each action via `lf_runtime_register_action`. Verify `lf_runtime_get_action_catalog_hash`. Use `lf_entity_create_seeded` and `lf_runtime_set_position_fixed` for seeded entities and initial coordinates. Compare frame hashes and fixed-point positions. See [06 · Unity Integration](06-Unity-Integration.md#simulation).

Deterministic execution disables native code generation. Its AST checks reject generalized iteration, `^`, non-integer and scientific-notation literals, `loadstring` and function-level `@native`. The sandbox restricts globals and `string.format`, disallows weak tables and freezes metatables. Match name interning order and catalog entries before `NameTable` and `ActionCatalog` freeze. Use [`@luauflow/det/fx`](../../Scripts/LuauFlow/det/fx.luau) for fixed-point math with a wire scale of 10000. Map keys must be strictly increasing. SplitMix64 seeds independent global and per-entity `Xoshiro256**` streams with snapshot and restore support.

Both deterministic execution and `ExternalLockstep` prohibit dynamic intent authorization. External `CheckModule` or `ValidateScript` rules require a stable nonzero `RulesHash`. C hosts use `lf_runtime_set_policy_options`. Match scripts, rules, seeds, input order and timestep. A deterministic staging batch exceeding the remaining inbound quota rejects all business events in the batch independently of worker sharding.

1. Compare the combined schema hash, action catalog hash and the fingerprint returned by `Runtime::GetPolicyHash()`, `lf_runtime_get_policy_hash` or managed `PolicyHash`. Replay format v2 records PolicyHash. A v1 recording requires a compatible default policy with a zero fingerprint.
2. Store inputs and reference frames in [`ReplayRecording`](../../include/luauflow/replay.hpp). Use `EncodeReplay` / `DecodeReplay` for the recording and `ValidateReplayHeader` to reject configuration differences. Compare outbound bytes, fixed positions and action results each frame. Core retains 1,024 FNV-1a 64-bit frame hashes excluding the debug range `0x00F0..0x00FF`.
3. Reproduce the divergence from a checkpoint and use `DumpDesync` to inspect the first difference.

**Cross-platform replay example.** Start from the same checkout and the [Release build in chapter 03](03-Getting-Started.md#build). From the Core repository root on Windows, use [LuauFlowReplay](../../tools_native/replay_main.cpp) to generate a 10,000-frame fixture. These paths assume a Visual Studio multi-configuration build.

```powershell
./build/Release/LuauFlowReplay.exe --generate-fixture build/reference.lfr --frames 10000 --hashes build/win64.txt --checkpoint-interval 500
```

In WSL Linux, open the same repository root. [BuildReplayLinux.py](../../Tools/BuildReplayLinux.py) builds the Linux executable. Verify the recording produced on Windows and compare the frame hash lists.

```sh
python3 Tools/BuildReplayLinux.py
./build-linux/LuauFlowReplay --verify build/reference.lfr --hashes build/linux.txt
cmp build/win64.txt build/linux.txt
```

Both verification commands should return zero. To inspect a divergence, add `--from-checkpoint 5000 --through-frame 5500 --desync-dump build/desync.txt` to the verification command, choosing a recorded checkpoint and the relevant frame range.

<a id="performance"></a>

## Message throughput and frame budgets

### Migrating a row handler to HFSM.map

Use a mapping when each input emits one result to the same entity and every result depends only on fields in that row and constants. A handler that calls `LF.emitSignal(ctx, p.Name, p.Param, p.Other)` can use this declaration.

```luau
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")
local Core = require("@luauflow-gen/Core.buffer.gen")

local echo = HFSM.map(Core.Id.Signal, Core.Id.EmitSignal, {
    Name = "Name",
    Param = "Param",
    Other = "Other",
})
HFSM.register(LF.name("Echo"), HFSM.define({
    name = "Echo", initial = "Active", stateNames = { "Active" },
    states = { Active = { on = { Signal = echo }, eventNames = { "Signal" } } },
}))
```

The keys name output fields. A string on the right names an input field. Use `Param = HFSM.addI32("Param", 1)` to increment each value, or `HFSM.subI32("Param", 1)` to subtract one. Numbers and booleans are constants. You can rename and reorder fields or change the total payload size. Types must match. Use NameId for names. Writers use the low 48 bits of a handle. A required handle needs a required source or a nonzero constant, and dispatch resolves it again. Only eligible generated scalar layouts support mapping.

The driver commits one row at a time and processes up to 256 consecutive rows per call, including isolated rows. If an arithmetic operation overflows or a write fails, earlier rows remain committed and the entity faults. Frame corruption and runtime resource faults still abort the frame. Waits, debugging, deterministic execution, custom readers or writers and internal posts use the reference implementation. Alternating entities and interleaving other message types shorten runs. Benchmark with the actual input order.

Keep a function in `on` for blackboard access, queries, transitions, actions, variable-length containers and other side effects. Choose `onBatch` for batch work or all-or-nothing forwarding. A state cannot declare a mapping and a batch handler for the same event. Deploy the native library, framework and generated protocols together. Older libraries without the driver can only use the script fallback. A new library rejects an Inbound module with a mismatched private driver version.

Rebuild C++ clients with the matching headers when upgrading. `MessageMeta`, `RuntimeStats` and frame tracing structures gained fields. Existing C ABI 1 structures retain their binary layouts.

### Explicit batches

Keep ordinary state handlers in `on` for work that depends on per-event transitions, waiting or side effects. For contiguous runs that a single callback can consume, provide both `on` and `onBatch`. Singletons, event waits, terminal callbacks, migration, lifecycle, async completions, deterministic worlds and older runtimes can all use the row handler.

```luau
local Core = require("@luauflow-gen/Core.buffer.gen")
local LF = require("@luauflow/core")

local function row(ctx, p)
    assert(LF.emitSignal(ctx, p.Name, p.Param, p.Other))
end

local function group(ctx, batch)
    if not batch:forward(Core.Id.EmitSignal) then
        -- No part of this batch was committed. The project decides how to retry.
        ctx.bb.overflow = true
    end
end

local active = {
    eventNames = { "Signal" },
    on = { Signal = row },
    onBatch = { Signal = group },
}
```

For computation, loop from 1 to `batch.count` and use `batch:read(i, ctx.bb.signalScratch)` with a preallocated writable plain table. Consume fields before reusing that table. A view covers at most 256 consecutive messages of the same type for one entity. Access it only inside the current callback and never yield. Transitions take effect at the end of the batch. Callback failure faults the entity without retrying or undoing commands already emitted. Forwarding checks fixed layouts, types and handle constraints. It skips the row callback and returns false on capacity or count rejection. Normal outbound authorization and handle resolution still apply.

```cpp
lf::RuntimeConfig config;
config.PerformanceConfig.GarbageCollection = lf::GCMode::Fixed;
config.PerformanceConfig.WatchdogClockInterval = 16;
```

```csharp
options.PerformanceConfig = new LfRuntimePerformanceConfig
{
    GarbageCollection = LfGCMode.Adaptive,
    WatchdogClockInterval = 16
};
```

Non-deterministic worlds default to Adaptive with a 64 KiB explicit GC ceiling. The runtime skips unnecessary work while the collector is paused and increases work under pressure. Use Fixed to restore the earlier behavior. A zero budget leaves automatic VM collection enabled. The watchdog checks every safepoint by default. Ordinary non-deterministic steps can opt into 8, 16, 32 or 64 with a final deadline check. No interval bounds the duration of a blocking native call. Boot, reload, first step and timeout recovery retain strict checks. Resource, deterministic and formula budgets still count each safepoint.

In UE, set `FLuauFlowWorldConfig.PerformanceConfig` before `BootWithConfig`. C# copies options when you call `LuauFlowRuntime.Create`. In Unity, set them before `LuauFlowWorld.Start`. In Godot, set the node's `PerformanceConfig` before adding it to the scene tree. The runtime starts in `_EnterTree`. Leave the optional managed configuration null for earlier ABI 1 libraries. Explicit unsupported requests fail before Boot. C callers check `LF_FEATURE_PERFORMANCE_CONFIG`, then use `lf_runtime_set_performance_config` with Size and Version 1. Deterministic worlds always use fixed GC and ignore wall-clock sampling. Performance settings do not change the policy fingerprint.

### Choosing a collector policy and measuring it

Adaptive measures new allocations and growth relative to the previous post-collection heap. It compares retained bytes across completed cycles. A paused, idle collector skips work except for a 1 KiB maintenance request every 120 frames. A running cycle still makes progress with no new pressure. Up to 8 KiB of new demand requests 8 KiB of work. Above that, ordinary requests start at 24 KiB. Allocation overhead counts toward demand. Slow cycles and successive increases in retained bytes raise the budget in stages. At 80% of the VM limit, Adaptive requests the full configured ceiling. The default ceiling is 64 KiB. One explicit call avoids repeatedly changing Luau's threshold. A work budget cannot guarantee a wall-clock limit.

For ordinary allocation requests of 32 KiB or more, the collector can spread work across more frames. During the first four steps of a cycle with no retained growth, Adaptive temporarily uses a multiplier of 140 for the explicit call. It restores the previous value before returning to script execution. This changes Luau's work and threshold calculations, so track peak memory as well as latency. Catch-up, emergency collection, Fixed, manual collection and deterministic execution keep the original multiplier.

For small Object worlds, disable worker staging if unused and leave enough control capacity for lifecycle bursts. For busy mixed worlds, start with the 64 KiB ceiling and measure peak usage and automatic assists before reducing it. Select Fixed before Boot for a constant request per frame. Zero disables explicit steps only. Deterministic worlds use fixed work and execute mappings through the reference implementation.

Run `python Tools/RunPerformance.py Perf.MapExecution --out build/map-trial` against a Release build. Use fresh output directories. Add `--mode map --watchdog 50` to check production defaults separately. Run `python Tools/RunGCMatrix.py --out build/gc-trial` for one platform's complete wall-clock matrix, including two ten-minute paced runs. Use `Perf.GCAttribution` and `Perf.GCPressure --detail` separately for phase and assist data. The `peakVM` high-water mark includes Boot and warmup. The `vm` column samples only the end of each frame.

---

[Previous · Unity Integration](06-Unity-Integration.md) · [Contents](../README.md)

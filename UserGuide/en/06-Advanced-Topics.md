# 06 · Advanced Topics

**English** | [简体中文](../zh-CN/06-Advanced-Topics.md) | [Table of Contents](../README.md)

---

> Custom Buffer protocols (`*.buffer.yaml`) and multi-target code generation are covered as a core foundation in [03 · Getting Started §4](./03-Getting-Started.md#4-defining-a-custom-buffer-protocol--code-generation-foundation). This chapter covers C/C++ embedding, networking & determinism, and UE Editor tooling & bytecode packaging.

## 1. Embedding Core in a Custom C++ / C Engine

`LuauFlow/` has zero Unreal Engine dependencies. Link it directly via [CMake](../../CMakeLists.txt) or consume its flat C ABI ([`include/luauflow/c_api.h`](../../include/luauflow/c_api.h)) from C, Rust, or C# P/Invoke.

### 1.1 Minimal C ABI Step Loop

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

For lockstep, set `cfg.DeterministicExecution = 1` and disable native code generation before creating the Runtime. Select a deterministic entry module. Replace Realtime with `LF_CORE_SCHEMA_DETERMINISM | LF_CORE_SCHEMA_PRESENTATION` and use the corresponding expected hash. Before Boot set the seed and instruction budget with `lf_runtime_configure_determinism`, enable `lf_runtime_configure_deterministic_sim` and register each action via `lf_runtime_register_action`. Verify `lf_runtime_get_action_catalog_hash`. Use `lf_entity_create_seeded` and `lf_runtime_set_position_fixed` for seeded entities and initial coordinates. Compare frame hashes and fixed-point positions. See [07 · Unity Integration](./07-Unity-Integration.md).

### 1.2 Synchronous Numeric Formula Evaluation via C ABI

For non-deterministic authoritative hosts that need synchronous numeric evaluation (such as damage formulas during `Idle` or inside `lf_runtime_step_with_callback`'s `Dispatching` window):

```c
// Configure and register before lf_runtime_boot(rt)
lf_runtime_configure_numeric_eval(rt, /*enabled=*/1, /*defaultSafepointBudget=*/10000, /*maxSourceBytes=*/65536);

LfNumericFormulaHandle damageFormula;
lf_runtime_register_numeric_formula(rt, "@game/Formulas/Damage.luau",
    /*arity=*/3, /*safepointBudget=*/0, &damageFormula);

if (lf_runtime_boot(rt) == 0) {
    const double inputs[3] = { 50.0, 20.0, 30.0 };
    double result = 0.0;
    if (lf_runtime_evaluate_numeric(rt, damageFormula, inputs, 3, &result) == LF_NUMERIC_OK) {
        // Use finite numeric result
    }
}
```

### 1.3 Watchdog budgets and load timings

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

---

## 2. Networking & Cross-Platform Determinism

### 2.1 Orthogonal Configuration & Presets

`FLuauFlowWorldConfig` separates networking policy into orthogonal dimensions and provides 3 presets (`ELuauFlowExecutionPreset`):

| Preset | VM Node Policy | Entity Spawn Policy | Step Driver | Completion Authority | Typical Use |
| --- | --- | --- | --- | --- | --- |
| `UEDefaultReplication` | `AuthorityOnly` | `HostLifecycleAuto` | `DefaultWorldTick` / `MassPhase` | `HostExecutor` | Standard Dedicated / Listen Server games |
| `ExternalSimulation` | `AllSimulationNodes` / `AuthorityOnly` | `ExternalCommandOnly` | `ExternalLogicFrame` | `ProjectSimulation` | External lockstep or project-driven simulation |
| `CoreDeterministic` | `AllSimulationNodes` | `ExternalCommandOnly` | `ExternalLogicFrame` | `CoreDeterministicSim` | RTS / lockstep / bit-exact offline replay |

### 2.2 Deterministic Sandbox & Cross-Platform Replay

Enabling `DeterministicExecution = true` activates the full deterministic guard suite:
1. **AST Static Guard**: Rejects generalized `for..in`, `^` exponentiation, non-integer/scientific-notation float literals, `loadstring`, and function-level `@native`; disables Native CodeGen.
2. **Runtime Sandbox**: Strips non-deterministic globals, replaces `string.format` with a deterministic whitelist, disallows weak tables (`__mode`) and freezes metatables, and freezes `NameTable` / `ActionCatalog` after load.
3. **53-Bit Fixed-Point Math, Ordered Maps & PRNG**: [`@luauflow/det/fx`](../../Scripts/LuauFlow/det/fx.luau) (128-bit overflow-checked arithmetic, integer CORDIC `sin`/`cos`/`atan2`/`sqrt`), strictly-ascending `map<K, V>` wire validation with frozen `NameTable`, plus global and per-entity SplitMix64 + Xoshiro256\*\* PRNGs with snapshot/restore.
4. **Per-Frame Hash Ring & Binary Replay**: Maintains a 1,024-frame FNV-1a 64-bit Outbound hash ring (excluding debug range `0x00F0..0x00FF`). Record replays, jump to checkpoints, and run `DumpDesync` bisecting via [`lf::det::ReplayRecorder`](../../include/luauflow/replay.hpp) / `LuauFlowReplay`.
   - Run [`python LuauFlow/Tools/BuildReplayLinux.py`](../../Tools/BuildReplayLinux.py) to verify 10,000-frame bit-exact parity between Win64 MSVC and WSL Linux GCC.
5. **Admission Matrix for GAS Ability Tasks & Sync Formulas**: Both `UAbilityTask_RunLuauScript` and synchronous numeric formula evaluation (`EnableNumericEval`) are designed for **non-deterministic authoritative worlds** (mutually exclusive with `DeterministicExecution` per World; predicting clients skip GAS ExecutionCalculation evaluation at entry).

---

## 3. UE Editor Tooling & `.luauc` Bytecode Packaging

`LuauFlowEditor` is strictly restricted to `Editor` targets and **never ships in Game, Client, or Server builds**.

### 3.1 Dependency-Graph Atomic Hot Reload

- Saving any `.luau` file (150 ms debounce), clicking the Editor toolbar button, or running `luauflow.reload` computes the reverse dependency closure and loads modules inside an isolated candidate environment.
- **Preserves Blackboards**: Active HFSM entities migrate in place while keeping `ctx.bb`.
- **Atomic Rollback & Formula Guard**: Syntax errors, load faults, or `SchemaHash` mismatches display an Editor toast and leave the live world untouched. Modifying a registered synchronous numeric formula module explicitly returns `HotReloadStatus::RestartRequired` rather than hot-swapping in place.

### 3.2 Unreal Visual Logger (VisLog)

- Open **Tools → Visual Logger** during PIE to inspect `LogLuauFlowVis` state timelines, 3D intent markers, and all 4 `ActionResult` outcomes.
- Use `luauflow.vislog.FilterEntity <EntityId>` to focus on a single Mass entity (`LF.DEBUG` is locked to `false` in deterministic mode).

### 3.3 `luau-lsp` Type Export

- Run **Tools → LuauFlow → Export Luau Type Definitions** to atomically generate/update `.luaurc`, `Saved/LuauFlow/luauflow.d.luau`, and `.vscode/settings.json`, giving VSCode full autocomplete and static checking for `@luauflow/*` and custom `LF.query.*` functions.

### 3.4 VSCode TCP DAP Debugger

1. Enable via **Tools → LuauFlow → Enable DAP Debugger** (or `luauflow.dap.Enable 1`; disabled by default, listens on `127.0.0.1:4711`).
2. Attach from VSCode to `127.0.0.1:4711` to set breakpoints, step across frame-end `coroutine.yield` boundaries, and inspect call stacks, `ctx.bb`, and upvalues.

### 3.5 Precompiled `.luauc` Bytecode-Only Packaging

For shipping builds and Dedicated Servers, compile scripts into `.luauc` bytecode so raw `.luau` sources are not packaged:

```powershell
# Compile all project & built-in scripts to .luauc
python LuauFlow/Tools/CompileScripts.py --project <YourUEProject>

# Mixed staging (e.g., a project containing both a deterministic World and a non-deterministic GAS World):
# Emits deterministic_verified.manifest (also compatible with det_verified.manifest) AND numeric_verified.manifest
python LuauFlow/Tools/CompileScripts.py --project <YourUEProject> `
    --deterministic `
    --numeric-formula @game/Formulas/Damage
```

Add the bytecode output folder to `DirectoriesToAlwaysStageAsUFS` in `Config/DefaultGame.ini`. Packaged builds load `.luauc` 1:1 through `LuauFlowVfs`, enforcing SHA-256 verification against `deterministic_verified.manifest` / `det_verified.manifest` for deterministic worlds and `numeric_verified.manifest` for numeric formula modules (while each World's Boot strictly enforces mutual exclusion between `DeterministicExecution` and `EnableNumericEval`).

---

Previous: [05 · Unreal Engine Integration](./05-UE-Integration.md) | [Table of Contents](../README.md) | [07 · Unity Integration](./07-Unity-Integration.md)

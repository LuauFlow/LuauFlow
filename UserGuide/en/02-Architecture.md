# 02 · Architecture

**English** · [简体中文](../zh-CN/02-Architecture.md) · [Contents](../README.md)

[Layers](#layers) · [Modules](#modules) · [Step](#step) · [Handles](#handles) · [Threading](#threading)

<a name="layers"></a>

## 2.1 Three-Layer Responsibility Boundary

| Layer | Responsibility | Examples |
|---|---|---|
| Project | Write state machines, interpret intents, call navigation, animation, ability or simulation systems and return terminal results | Luau scripts, project protocols and executors |
| Host | Bind entities, advance frames, resolve handles and route intents per entity | [UE Actor / Mass / Virtual](05-UE-Integration.md) and [Unity Object / Entities](06-Unity-Integration.md) |
| Core | Own a VM, module cache, name table, schemas, action tickets, scheduler and deterministic state per instance | [C++ Runtime](../../include/luauflow/runtime.hpp), [C ABI](../../include/luauflow/c_api.h) and [built-in scripts](../../Scripts/LuauFlow) |

One engine world can contain several runtimes. Each has its own logical frames, script roots, policies and resource limits. Hosts look up contexts by `RuntimeKey`. The default key is 0. An explicit lookup for a missing key fails. Each host object or ECS entity can belong to only one runtime at a time.

**Core decoupling invariants**:
- **Coordinate-system and unit agnostic**: Neither Core nor built-in Luau scripts assume Z-up/Y-up or cm/m; `vec3` values pass through untouched.
- **Intent vs. execution separation**: A message ID defines *what* intent is requested; the entity's bound executor defines *who* executes it and *how*.
- **Unidirectional state flow**: Hosts never pull Luau blackboards directly. When presentation mirroring is needed, the optional `CorePresentation` protocol pushes 16-byte `SyncedState` updates on dirty entities.

---

<a name="modules"></a>

## 2.2 Module & Plugin Dependencies

### Engine-Agnostic Core (`LuauFlow/`)

- **[`LuauFlowCore`](../../CMakeLists.txt) (C++20 library)**: Depends solely on the C++20 standard library and prebuilt Luau 0.750 static libraries (`Luau.Common`, `Luau.Ast`, `Luau.Bytecode`, `Luau.Compiler`, `Luau.CodeGen`, `Luau.VM`, plus `LuauFlowThirdPartyBridge`). Core code compiles with **no exceptions and no RTTI**; `Luau.VM` uses `LUA_USE_LONGJMP=1`, and all allocating or error-throwing Luau calls run behind a protected trampoline so OOM never triggers `abort()`.
- **Managed hosts**. [`LuauFlow.Protocol`](../../csharp/LuauFlow.Protocol) handles wire data. [`LuauFlow.Runtime`](../../csharp/LuauFlow.Runtime) wraps ABI 1 through P/Invoke and owns the callback handles, schema handshake and Step borrow window. [`LuauFlow.Object`](../../csharp/LuauFlow.Object) and [`LuauFlow.ECS`](../../csharp/LuauFlow.ECS) each depend on Runtime. All four assemblies target .NET Standard 2.1 and C# 9.
- **Unity adapters**. Only [`com.luauflow.entities`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities) depends on Unity Entities. In mixed worlds the Entities fixed-step group drives the shared Runtime. A GameObject executor receives the same intent contract as an ECS batch. See [06 · Unity Integration](./06-Unity-Integration.md).

### Unreal Engine Plugin Suite

The [UE integration](https://github.com/LuauFlow/LuauFlowUEPlugin) is physically split into **1 required core plugin + 2 opt-in host plugins + 3 independent extension plugins** (all extension plugins set `"EnabledByDefault": false` so unused plugins are never compiled by UBT):

```text
LuauFlowCore (Required — zero dependency on AIModule / GAS / Mass*)
 ├── LuauThirdParty   (External: prebuilt Luau static libs + exception-safe C bridge)
 ├── LuauFlowNative   (Runtime: compiles LuauFlow/src directly, zero UE headers)
 ├── LuauFlowRuntime  (Runtime: ULuauFlowSubsystem, StepDriver, QueryContext, ULuauFlowScriptBinding, composite Virtual router, sync numeric formula bridge, ILuauFlowMigrationTarget)
 └── LuauFlowEditor   (Editor Only: Hot Reload, VisLog, Type Export, DAP — never in Server/Game)

LuauFlowActor (Opt-in — minimal Object host, no Mass / GAS dependency)
 └── Depends on: LuauFlowRuntime

LuauFlowActorGAS (Optional Extension, EnabledByDefault: false)
 └── Depends on: GameplayAbilities, GameplayTags, GameplayTasks, LuauFlowActor, LuauFlowRuntime
     (ULuauFlowGASBridge, UAbilityTask_RunLuauScript, ApplyEffectToTarget, ULuauFlowGameplayEffectExecutionCalculation)

LuauFlowMass (Opt-in — minimal ECS host, no LuauFlowActor / MassMovement / VAT / Bubble)
 └── Depends on: MassEntity, MassCommon, MassSignals, MassSpawner, LuauFlowRuntime

LuauFlowMassStandard (Optional Extension, EnabledByDefault: false)
 └── Depends on: MassLOD, MassMovement, MassNavigation, MassRepresentation, MassReplication, LuauFlowMass, LuauFlowRuntime

LuauFlowMassActorBridge (Optional Extension, EnabledByDefault: false — does NOT link LuauFlowActor)
 └── Depends on: MassActors, MassRepresentation, LuauFlowMass, LuauFlowRuntime
     (Interacts with Actors solely via UINTERFACE ILuauFlowMigrationTarget in LuauFlowRuntime)
```

---

<a name="step"></a>

## 2.3 Single-Step Frame Flow

Each running instance resumes its orchestration coroutine once per logical step.

1. On the owner thread drain receipts and gather spawn, despawn, rebind and project events. The driver checks its token and frame sequence. `BeginStep` seals Inbound.
2. `lua_resume` runs Luau. The framework checks token and epoch, dispatches HFSM events, resumes waiting coroutines and writes intents and optional dirty presentation snapshots to Outbound.
3. Core validates schemas and entity references, then applies [intent authorization](07-Advanced-Topics.md#intents). Only eligible host actions receive completion tickets. Deterministic actions run under their designated authority.
4. The host dispatches by HostType, entity and message ID. The authority reports one `Failed` if a required executor is missing or rejects the request. New events and receipts go to the next frame.
5. Pair every successful `BeginStep` with `EndStep`. Keep only copied arguments and tickets after the borrowed view expires.

<a name="handles"></a>

## 2.4 Handles, Epochs & Completion Authority

### 64-Bit Handle Encoding

`FLuauFlowHandle` / `lf::Handle` is an 8-byte value type:
- **High 8 bits (bits 56–63)**: `HostType` (`0 = Invalid`, `1 = Object` [Actor in UE], `2 = ECS` [Mass in UE], `3 = Virtual`, `128+ = Custom`).
- **Low 48 bits.** EntityId includes a slot and generation local to a runtime. A rebind preserves it and updates HostType and HostEpoch. Two runtimes can issue identical handles. Include the [RuntimeId](07-Advanced-Topics.md#identity) in cross-runtime indexes.
- All entity references inside Outbound payloads are resolved by their low 48 bits via `HandleRegistry::ResolveById()`.

### Immutable Tickets & Ghost-Event Rejection

Every async intent (identified by `async_token_field` in its `.buffer.yaml`) is protected by three layers:
1. **Monotonic `ActionToken`** (skipping `0`): Exiting a state automatically emits `CancelAction` and invalidates the old token immediately.
2. **Monotonic `HostEpoch`**: Incremented on every host rebind; stale completions from the previous host are silently dropped.
3. **Immutable `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)`**: Executors must present the exact ticket issued at dispatch time when calling `SubmitActionDone`, preventing pooled/recycled Actors from waking a newly bound entity.

---

<a name="threading"></a>

## 2.5 Threading & Exclusive Step Driver

- **Single-Threaded VM & Restricted Synchronous Numeric Evaluation**: The Luau VM is accessed strictly on the main thread / UE GameThread. Behavior orchestration always runs in a single `lua_resume` per logic frame. In non-deterministic authoritative worlds that explicitly enable `EnableNumericEval`, hosts may also invoke pre-registered pure numeric formulas synchronously via `lua_pcall` strictly during `{FramePhase::Idle, FramePhase::Dispatching}` windows (covering immediate GAS `ExecutionCalculation` runs triggered while dispatching `ApplyEffectToTarget`). Formula execution runs on a dedicated, isolated read-only Luau thread (no `_G` fallback, AST-whitelisted, interpreted, non-reentrant—including blocking `CollectGarbage()` during eval—and protected by an independent safepoint budget decoupled from the main `WatchdogMs`).
- **Mass Parallel Safety**: Mass worker threads never touch the Luau VM. Off-thread events are staged in a thread-safe `InboundStaging` queue and merged on the GameThread; Outbound dispatch runs on the GameThread within the frozen permissions declared in `FLuauFlowMassAccessRegistry`.
- **Exclusive driver.** Object and ECS in one instance share a clock. UE selects `DefaultWorldTick`, `MassPhase` or `ExternalLogicFrame` via `StepDriverMode`. Unity selects `EnginePlayerLoop`, `EcsSystemGroup` or `ExternalLogicFrame`. Claim one driver token per instance.
- **Serial execution.** A shared driver phase advances instances in key order. Workers stage candidates and the owner thread validates and submits them. Never step a second runtime recursively from a Step or reverse callback. Copy values and deliver them at the receiving instance’s next valid frame boundary. See [runtime boundaries](07-Advanced-Topics.md#isolation).

---

[Previous · Overview](01-Overview.md) · [Contents](../README.md) · [Next · Getting Started](03-Getting-Started.md)

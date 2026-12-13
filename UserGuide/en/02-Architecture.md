# 02 · Architecture

**English** | [简体中文](../zh-CN/02-Architecture.md) | [Table of Contents](../README.md)

---

## 1. Three-Layer Responsibility Boundary

LuauFlow enforces a strict three-layer architecture:

```text
+-----------------------------------------------------------------------+
|  Layer 3 · Project Layer (Your Game / Simulation)                     |
|  - Business Luau scripts (HFSM machines & behavior orchestration)     |
|  - Custom project protocols (0x8000..0xFFFF)                          |
|  - Per-entity intent executors (Nav/Move, Vehicles, Abilities, LOD)   |
+-----------------------------------+-----------------------------------+
                                    | Intent Dispatch / SubmitActionDone
+-----------------------------------v-----------------------------------+
|  Layer 2 · Host Integration Layer (UE Plugins or Custom Host)         |
|  - LuauFlowCore: Thin bridge, StepDriver token, QueryContext, Editor  |
|  - LuauFlowActor / LuauFlowMass: Lifecycle, Handle resolution, Routing|
|  - Extensions: LuauFlowActorGAS / LuauFlowMassStandard / Bridge       |
+-----------------------------------v-----------------------------------+
                                    | Inbound / Outbound Binary Buffers
+-----------------------------------v-----------------------------------+
|  Layer 1 · LuauFlow Core (LuauFlow/, 100% Engine-Agnostic)            |
|  - C++20 Runtime (lf::Runtime, HandleRegistry, SchemaRegistry, Debug) |
|  - Flat C ABI (luauflow/c_api.h) & Determinism (AST/Fixed/PRNG/Replay)|
|  - Built-in Luau (@luauflow/hfsm, scheduler, actions, presentation)   |
+-----------------------------------------------------------------------+
```

**Core decoupling invariants**:
- **Coordinate-system and unit agnostic**: Neither Core nor built-in Luau scripts assume Z-up/Y-up or cm/m; `vec3` values pass through untouched.
- **Intent vs. execution separation**: A message ID defines *what* intent is requested; the entity's bound executor defines *who* executes it and *how*.
- **Unidirectional state flow**: Hosts never pull Luau blackboards directly. When presentation mirroring is needed, the optional `CorePresentation` protocol pushes 16-byte `SyncedState` updates on dirty entities.

---

## 2. Module & Plugin Dependencies

### 2.1 Engine-Agnostic Core (`LuauFlow/`)

- **[`LuauFlowCore`](../../CMakeLists.txt) (C++20 library)**: Depends solely on the C++20 standard library and prebuilt Luau 0.748 static libraries (`Luau.Common`, `Luau.Ast`, `Luau.Bytecode`, `Luau.Compiler`, `Luau.CodeGen`, `Luau.VM`, plus `LuauFlowThirdPartyBridge`). Core code compiles with **no exceptions and no RTTI**; `Luau.VM` uses `LUA_USE_LONGJMP=1`, and all allocating or error-throwing Luau calls run behind a protected trampoline so OOM never triggers `abort()`.
- **Managed hosts**. [`LuauFlow.Protocol`](../../csharp/LuauFlow.Protocol) handles wire data. [`LuauFlow.Runtime`](../../csharp/LuauFlow.Runtime) wraps ABI 1 through P/Invoke and owns the callback handles, schema handshake and Step borrow window. [`LuauFlow.Object`](../../csharp/LuauFlow.Object) and [`LuauFlow.ECS`](../../csharp/LuauFlow.ECS) each depend on Runtime. All four assemblies target .NET Standard 2.1 and C# 9.
- **Unity adapters**. Only [`com.luauflow.entities`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.1.0/Packages/com.luauflow.entities) depends on Unity Entities. In mixed worlds the Entities fixed-step group drives the shared Runtime. A GameObject executor receives the same intent contract as an ECS batch. See [07 · Unity Integration](./07-Unity-Integration.md).

### 2.2 Unreal Engine Plugin Suite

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

## 3. Single-Step Frame Flow

The Luau VM is resumed **at most once per logic frame**:

```text
1. [Before Step] Host subsystems enqueue Inbound events (Spawn/Despawn, Gameplay Events, ActionDone, Rebind)
       │  * Events emitted during Step/Dispatch automatically go to the next-frame queue.
       ▼
2. [StepDriver] Invokes Runtime::BeginStep(dt, frameIndex) / StepFrame
       │  - Seals current-frame Inbound; validates exclusive StepDriver token & non-reentrancy
       │  - Single lua_resume wakes the Luau Step coroutine
       ▼
3. [Luau Batch Execution]
       │  - Drains Inbound: lifecycle hooks, HFSM event dispatch, (Token, HostEpoch)-checked wakeups
       │  - Advances timers and resumed coroutines, writing Outbound intents (MoveTo / PlayAction / Custom)
       │  - Flushes dirty optional presentation mirrors (SetSyncedState)
       │  - Yields at frame end; records optional deterministic frame hash
       ▼
4. [Host Outbound Dispatch]
       │  - Level-1 routing by HostType / protocol range to Actor/Mass/custom Dispatchers
       │  - Resolves low 48-bit EntityId -> entity's cached Intent Executor
       │  - Async intents receive an immutable FLuauFlowActionTicket from Runtime
       │  - Acceptance failures (missing executor / !SupportsIntent / queue full) emit one ActionDone(Failed)
       ▼
5. [End Step] Runtime::EndStep() closes the read-only Outbound borrow window and notifies observers/VisLog
```

---

## 4. Handles, Epochs & Completion Authority

### 4.1 64-Bit Handle Encoding

`FLuauFlowHandle` / `lf::Handle` is an 8-byte value type:
- **High 8 bits (bits 56–63)**: `HostType` (`0 = Invalid`, `1 = Object` [Actor in UE], `2 = ECS` [Mass in UE], `3 = Virtual`, `128+ = Custom`).
- **Low 48 bits (bits 0–47)**: Globally unique logical `EntityId`. When an entity rebinds between ECS and Object hosts (e.g., UE Mass ↔ Actor), the low 48 bits remain unchanged while `HostType` and `HostEpoch` update.
- All entity references inside Outbound payloads are resolved by their low 48 bits via `HandleRegistry::ResolveById()`.

### 4.2 Immutable Tickets & Ghost-Event Rejection

Every async intent (identified by `async_token_field` in its `.buffer.yaml`) is protected by three layers:
1. **Monotonic `ActionToken`** (skipping `0`): Exiting a state automatically emits `CancelAction` and invalidates the old token immediately.
2. **Monotonic `HostEpoch`**: Incremented on every host rebind; stale completions from the previous host are silently dropped.
3. **Immutable `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)`**: Executors must present the exact ticket issued at dispatch time when calling `SubmitActionDone`, preventing pooled/recycled Actors from waking a newly bound entity.

---

## 5. Threading & Exclusive Step Driver

- **Single-Threaded VM & Restricted Synchronous Numeric Evaluation**: The Luau VM is accessed strictly on the main thread / UE GameThread. Behavior orchestration always runs in a single `lua_resume` per logic frame. In non-deterministic authoritative worlds that explicitly enable `EnableNumericEval`, hosts may also invoke pre-registered pure numeric formulas synchronously via `lua_pcall` strictly during `{FramePhase::Idle, FramePhase::Dispatching}` windows (covering immediate GAS `ExecutionCalculation` runs triggered while dispatching `ApplyEffectToTarget`). Formula execution runs on a dedicated, isolated read-only Luau thread (no `_G` fallback, AST-whitelisted, interpreted, non-reentrant—including blocking `CollectGarbage()` during eval—and protected by an independent safepoint budget decoupled from the main `WatchdogMs`).
- **Mass Parallel Safety**: Mass worker threads never touch the Luau VM. Off-thread events are staged in a thread-safe `InboundStaging` queue and merged on the GameThread; Outbound dispatch runs on the GameThread within the frozen permissions declared in `FLuauFlowMassAccessRegistry`.
- **Exclusive `StepDriver`**: Each `ULuauFlowSubsystem` selects **one** driver before boot (`DefaultWorldTick`, `MassPhase`, or `ExternalLogicFrame`) and issues a move-only `FLuauFlowStepDriverToken`. Enabling `LuauFlowMass` never hijacks a world's existing step driver automatically.

---

Previous: [01 · Overview](./01-Overview.md) | Next: [03 · Getting Started](./03-Getting-Started.md)

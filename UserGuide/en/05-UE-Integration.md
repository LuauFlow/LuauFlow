# 05 · Unreal Engine Integration

**English** | [简体中文](../zh-CN/05-UE-Integration.md) | [Table of Contents](../README.md)

---

For GameObjects and Unity Entities, follow [07 · Unity Integration](./07-Unity-Integration.md). The UE Actor and Mass integrations share the action contract. UE replication, GAS and host migration remain engine-specific.

## 1. Choosing Your Plugin Combination

Enable only the [UE plugins](https://github.com/LuauFlow/LuauFlowUEPlugin) your project needs (all 3 optional extension plugins default to `"EnabledByDefault": false` and are excluded from UBT unless explicitly enabled):

| Use Case | Required | Opt-in Plugins |
| --- | --- | --- |
| Actor-based NPC / Vehicle AI | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor] |
| Actor + Gameplay Ability System (GAS) | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowActorGAS`][LuauFlowActorGAS] |
| Custom ECS / Lockstep Mass Simulation | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass] |
| Standard UE Mass Crowds (Movement/VAT/Bubble) | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassStandard`][LuauFlowMassStandard] |
| Dynamic Mass Crowd ↔ Full Actor LOD Migration | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassActorBridge`][LuauFlowMassActorBridge] (and optionally [`LuauFlowMassStandard`][LuauFlowMassStandard]) |

---

## 2. `LuauFlowCore`: Subsystem & Configuration

### 2.1 `ULuauFlowSubsystem` (`UWorldSubsystem`)

`ULuauFlowSubsystem` owns the per-world `lf::Runtime` instance:
- **Exclusive `StepDriver`**: Configure `FLuauFlowWorldConfig::StepDriver` as `DefaultWorldTick`, `MassPhase`, or `ExternalLogicFrame`. Custom drivers acquire a move-only `FLuauFlowStepDriverToken` before boot and pass it to `StepFrame` each logic frame.
- **Single Completion Authority Entry**: Whenever an async action finishes (Actor, Mass, or custom simulation), submit its result on the GameThread using the immutable ticket issued at dispatch:
  ```cpp
  Subsystem->SubmitActionDone(Ticket, static_cast<uint8>(lf::gen::Core::ActionResult::Succeeded));
  ```
- **Read-Only Queries (`ILuauFlowQueryProvider`)**: Call `RegisterQueryProvider` to expose read-only world queries to `LF.query.*` in Luau (e.g., distance checks, team queries, traces). Queries must never mutate world state.
- **Optional `ULuauFlowActionCatalog`**: When `CorePresentation` is enabled, assign a shared `ActionCatalog` asset so Actor and Mass share identical `NameId → uint8 ActionId` mappings.
- **Shared Virtual Script Binding (`ULuauFlowScriptBinding` & `ILuauFlowVirtualIntentExecutor`)**: Non-Actor UObject hosts—such as a project `UWorldSubsystem` (e.g., encounter/wave director) or `UAbilityTask_RunLuauScript`—can own a `ULuauFlowScriptBinding`, configure `ScriptModule` + `Executor`, and call `Start(World)`, `PostSignal(...)` / `PostMessage(...)`, and `Stop()`. `ULuauFlowSubsystem` composes a per-World `Virtual` dispatcher that routes intents by logical handle (coexisting cleanly with custom `Virtual` dispatchers) and broadcasts `OnRuntimeUnavailableDelegate` (`BootFailed` / `Faulted` / `Reset` / `WorldTeardown`) so bindings can clear stale handles and call `ResetForRebind()` cleanly.
- **Opt-In Synchronous Numeric Formula Bridge**: Enable `FLuauFlowWorldConfig::bEnableNumericFormulaEval` (mutually exclusive with `bDeterministicExecution`) and set `NumericFormulaSafepointBudget`, register formula modules during boot, and invoke `ULuauFlowSubsystem::EvaluateNumericFormula(...)` during `{Idle, Dispatching}` windows (profiled under `STAT_LuauFlow_NumericEval`).

### 2.2 `LuauFlowUEConvert.h`

Generated `*.buffer.gen.hpp` headers use engine-agnostic POD types (`lf::Vec3`, etc.). Include `LuauFlowUEConvert.h` in UE C++ for zero-overhead inline conversion to `FVector`, `FRotator`, and related UE types.

### 2.3 Configuring the watchdog in PIE

Set these optional fields on `FLuauFlowWorldConfig` before `BootWithConfig`. Each budget CVar defaults to `-1` and inherits the World setting. Overrides apply at the next Boot.

| World field | Console variable | Default |
| --- | --- | --- |
| `ScriptWatchdogMs` | `luauflow.watchdog.Ms` | 50 ms for regular frames |
| `BootWatchdogMs` | `luauflow.watchdog.BootMs` | 2000 ms |
| `HotReloadWatchdogMs` | `luauflow.watchdog.HotReloadMs` | 1000 ms |
| `FirstStepWatchdogMs` | `luauflow.watchdog.FirstStepMs` | Resolved regular frame budget |

For a large initial Mass spawn, set `Config.FirstStepWatchdogMs = 1000u;` on the project's existing configuration. Later frames retain the regular limit. Inspect `ULuauFlowSubsystem::GetWorldConfig()` after Boot to see the resolved settings.

Shipping and deterministic worlds disable wall-clock timeouts. The deterministic preset requires a zero master setting. An explicit `ScriptWatchdogMs = 0` disables all phases even if a console override is positive. Setting `luauflow.watchdog.Ms 0` also disables all phases. Zero on a phase-specific setting only disables that phase.

Run `luauflow.watchdog.LogTimings 1` before entering PIE to log successful Boot and HotReload timings in the Output Log. Use `0` to turn these summaries off. Failure diagnostics remain available. For `Watchdog exceeded`, check `Phase` and `Budget`. Boot and HotReload diagnostics also report `Elapsed`, `CurrentModule` and `SlowestModule`. See [load timing fields and timeout behavior](./06-Advanced-Topics.md#13-watchdog-budgets-and-load-timings).

---

## 3. `LuauFlowActor`: Object / Actor Host Integration

`LuauFlowActor` provides a minimal Actor binding without forcing `AAIController`, `UCharacterMovementComponent`, or `UMotionWarpingComponent`:

1. **Attach `ULuauFlowComponent`**: Add `ULuauFlowComponent` to any Luau-driven Actor and set `ScriptName` to match `HFSM.register(LF.name(...))`.
2. **Register an Executor Factory**: Call `ULuauFlowActorSubsystem::RegisterExecutorFactory` at startup to return project-specific `ILuauFlowActorIntentExecutor` instances per Actor type (character, vehicle, turret, etc.).
3. **Implement `ILuauFlowActorIntentExecutor`**:
   - `SupportsIntent(uint16 MessageId)`: Declares handled intent IDs; unsupported async intents automatically emit `ActionDone(Failed)`.
   - `ExecuteIntent(LogicalHandle, OptionalComponent, Msg, OptionalTicket)`: Copies needed payload fields and `*OptionalTicket`, then starts the async task.
   - `CancelAction(LogicalHandle, OptionalComponent, Token)`: Aborts any in-flight task matching `Token` and clears its ticket.
   - `OnEntityUnbinding(...)`: Cancels all in-flight tasks and delegates before unbinding or pooling the Actor.
   - `HandleRequestDespawn(...)`: Responds to `LF.requestDespawn`—your project decides whether to `Destroy()`, play a death sequence, or return to a pool.
4. **Optional Presentation Mirror**: When `CorePresentation` is enabled, use `ULuauFlowComponent`'s replicated 16-byte `FLuauFlowSyncedState` with `ULuauFlowAnimInstance` and `ULuauFlowActionSet` to drive AnimBP states and Montages.

---

## 4. `LuauFlowActorGAS`: Optional GAS Integration

Enable `LuauFlowActorGAS` (`EnabledByDefault: false`) for full Gameplay Ability System integration across three complementary layers:

### 4.1 Actor GAS Bridge (`ULuauFlowGASSubsystem` & `ULuauFlowGASBridge`)
- Map Luau intents to `UGameplayAbility` activation by `GameplayTag`, automatically submitting `Succeeded` / `Cancelled` / `Failed` via the stored `FLuauFlowActionTicket` when the ability finishes or cancels.
- Forward selected `GameplayTag` changes into Luau `Inbound` events so HFSMs can orchestrate combos and interrupts without coupling scripts to `UAbilitySystemComponent`.

### 4.2 Ability Script Orchestration (`UAbilityTask_RunLuauScript`)
- Exposed to both Blueprints (`Run Luau Script`) and C++ (`UAbilityTask_RunLuauScript::RunLuauScript`), sharing `LuauFlowRuntime`'s `ULuauFlowScriptBinding` infrastructure.
- Each ability activation spawns an isolated `Virtual` script instance, delivers `AbilityScriptStarted` (carrying caster, target, `ParamTag`, `Magnitude`, `TargetSlotCount`, and `CustomScalars: map<name, f32>`), and listens for `AbilityScriptFinished` to broadcast `OnCompleted` / `OnFailed` / `OnCancelled`.
- Automatically cancels in-flight actions, revokes binding identity `(RuntimeId, Handle)`, and cleans up on Ability end/cancel, Runtime fault, or World reset so Abilities never hang.

### 4.3 Source/Target GameplayEffect Application (`ApplyEffectToTarget`, `0x1284`)
- Retains existing self-apply `ApplyEffect` semantics while adding an awaitable `ApplyEffectToTarget` intent ([`ActorGAS.buffer.yaml`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml) / [`@luauflow-gas/gas`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Scripts/gas.luau)):
  - **`EffectTarget` (`oneof`)**: Either `Entity` (`handle`, `required: true`, automatically visited by generated `VisitHandles`) or `Slot` (`u16`, 1-based index into the flattened, hole-preserving `FGameplayAbilityTargetDataHandle` slot table—max 32 slots—allowing abilities to affect ASC-only Actors without LuauFlow entities).
  - **Pooled-Actor & Authority Safety**: Captured slots snapshot `(RuntimeId, Handle, HostEpoch)` for targets with `ULuauFlowComponent` so pooled/rebound Actors are rejected (`Failed`); both Actor and Ability paths enforce source ASC authority before creating specs.
  - **Context & Dynamic `SetByCaller`**: Ability activations `Duplicate()` `Ability->MakeEffectContext(...)` (preserving `Instigator`, `EffectCauser`, `Ability`, and `SourceObject`), attach the slot's copied `FHitResult` when present, apply whitelisted `SetByCaller: map<name, f32>` (up to 64 entries), and map `AppliedHandle.WasSuccessfullyApplied()` to `ActionDone` (`Succeeded` for Instant/Duration/Periodic; `Failed` when blocked by Immunity or Application Tags).

### 4.4 Synchronous Luau Execution Calculations (`ULuauFlowGameplayEffectExecutionCalculation`)
- Abstract, `Blueprintable` subclass of `UGameplayEffectExecutionCalculation` with **strictly read-only CDO configuration** (zero mutable runtime state on the CDO):
  - Configure `FormulaModulePath`, ordered multi-source `TArray<FLuauFlowExecutionInput>` (`CapturedAttribute`, `SetByCallerTag`, `SpecMeta [Level/StackCount/Period]`, `Constant`), `OutputAttribute`, `OutputModifierOp`, `bClampOutput` / `MinOutput` / `MaxOutput`, and optional `SafepointBudgetOverride`.
  - Override `GatherCustomInputs(const FGameplayEffectCustomExecutionParameters&, TArray<double, TInlineAllocator<16>>& InOutInputs) const` (with `CustomInputCount`) to append arbitrary custom numeric inputs—and declare additional captures directly in `RelevantAttributesToCapture` (preserved and deduplicated across `RebuildAttributeCaptures()`).
- Register native or Blueprint Calculation classes before World boot via `ULuauFlowGASSubsystem::RegisterExecutionCalculation(...)`. Multiple Calculations can share one compiled formula module with distinct safepoint budgets; handles are cached per `(RuntimeId, CalculationClass)` to support concurrent multi-PIE worlds.
- At execution time, `Execute_Implementation` resolves `UWorld*` from `TargetASC->GetWorld()`, enforces the authority gate at entry (skipping predicting clients), respects GAS attribute snapshot & periodic semantics, evaluates synchronously in `{Idle, Dispatching}` windows, and emits zero modifiers on error/budget-exceeded/NaN/OOM while keeping subsequent frames healthy.

---

## 5. `LuauFlowMass` & `LuauFlowMassStandard`: Mass ECS Integration

### 5.1 Minimal ECS Binding (`LuauFlowMass`)

`LuauFlowMass` stays strictly minimal—it never attaches standard Mass movement, VAT, or Replication Bubbles automatically:
1. Add `UMassLuauFlowTrait` to your Entity Config asset (attaches only Handle/Epoch Fragments and script binding metadata).
2. Register your `ILuauFlowMassIntentExecutor` with `ULuauFlowMassSubsystem`:
   - Declare all accessed Fragments in `RegisterFragmentAccess(FLuauFlowMassAccessRegistry&)` (frozen and deduplicated at boot, distinguishing Direct vs. Indirect access).
   - Apply intent changes inside `ExecuteIntent(Context, LogicalHandle, OptionalVisualEntity, Message, OptionalTicket)`, deferring structural changes via `Context.CommandBuffer`.
3. Set `FLuauFlowWorldConfig::StepDriver` to `MassPhase` to drive steps from Mass (or keep `ExternalLogicFrame` for custom simulation loops).
4. Off-thread Mass processors enqueue events via thread-safe `InboundStaging`, which merges cleanly on the GameThread.

### 5.2 Standard Mass Extension (`LuauFlowMassStandard`)

For turnkey UE Mass movement, VAT presentation, and per-client Replication Bubbles:
- Enable `LuauFlowMassStandard` in `.uproject`.
- Add standard traits (e.g., `UMassLuauFlowStandardMoveTrait`) to Entity Configs that want standard Mass behavior.
- Standard processors **only match entities that explicitly opt in**, leaving minimal custom-simulation Mass entities untouched in the same World.

---

## 6. `LuauFlowMassActorBridge`: Lossless Actor ↔ Mass Rebinding

Enable `LuauFlowMassActorBridge` to explicitly rebind live entities between Mass and Actors through `ULuauFlowMassActorBridgeSubsystem`:

- **Zero link dependency on `LuauFlowActor`**: Communicates with Actors strictly through the `UINTERFACE ILuauFlowMigrationTarget` in `LuauFlowRuntime`.
- **Preserves Identity & Blackboard**: Keeps the low 48-bit `EntityId` and Luau `ctx.bb` intact while incrementing `HostEpoch` so stale completions from the old host are automatically discarded.
- **In-Flight Action Handoff (`MigrationHandoffPolicy`)**: Controlled per executor via `GetMigrationHandoffPolicy`:
  - `Cancel` (default): Cancels the old host's active action.
  - `Reemit`: Re-emits the current intent to the new host (multiple rebinds in one frame coalesce into a single re-emit to the final host).
  - `ContinueExisting`: If the new host executor returns `true` from `CanAcceptContinuedTicket`, Runtime atomically issues a replacement ticket with the new Handle and `NewEpoch` via `NotifyMigrationTicketIssued` / `OnMigrationTicketIssued`.

---

Previous: [04 · Luau Scripting](./04-Luau-Scripting.md) | Next: [06 · Advanced Topics](./06-Advanced-Topics.md)

[LuauFlowCore]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore
[LuauFlowActor]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor
[LuauFlowMass]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass
[LuauFlowActorGAS]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS
[LuauFlowMassStandard]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard
[LuauFlowMassActorBridge]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge

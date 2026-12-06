# 05 · Unreal Engine Integration

**English** | [简体中文](../zh-CN/05-UE-Integration.md) | [Table of Contents](../README.md)

---

## 1. Choosing Your Plugin Combination

Enable only the plugins your project needs (all 3 optional extension plugins default to `"EnabledByDefault": false` and are excluded from UBT unless explicitly enabled):

| Use Case | Required | Opt-in Plugins |
| --- | --- | --- |
| Actor-based NPC / Vehicle AI | `LuauFlowCore` | `LuauFlowActor` |
| Actor + Gameplay Ability System (GAS) | `LuauFlowCore` | `LuauFlowActor`, `LuauFlowActorGAS` |
| Custom ECS / Lockstep Mass Simulation | `LuauFlowCore` | `LuauFlowMass` |
| Standard UE Mass Crowds (Movement/VAT/Bubble) | `LuauFlowCore` | `LuauFlowMass`, `LuauFlowMassStandard` |
| Dynamic Mass Crowd ↔ Full Actor LOD Migration | `LuauFlowCore` | `LuauFlowActor`, `LuauFlowMass`, `LuauFlowMassActorBridge` (and optionally `LuauFlowMassStandard`) |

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

### 2.2 `LuauFlowUEConvert.h`

Generated `*.buffer.gen.hpp` headers use engine-agnostic POD types (`lf::Vec3`, etc.). Include `LuauFlowUEConvert.h` in UE C++ for zero-overhead inline conversion to `FVector`, `FRotator`, and related UE types.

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

Enable `LuauFlowActorGAS` to connect Luau intents to `UGameplayAbility` via `ULuauFlowGASSubsystem` and `FLuauFlowGASBridge`:
- Activate abilities by `GameplayTag` and automatically submit `Succeeded` / `Cancelled` / `Failed` via the stored `FLuauFlowActionTicket` when the ability ends or cancels.
- Forward selected `GameplayTag` changes into Luau `Inbound` events so HFSMs can orchestrate combos and interrupts without coupling scripts directly to `UAbilitySystemComponent`.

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

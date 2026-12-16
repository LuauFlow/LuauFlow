# 05 · Unreal Engine Integration

**English** · [简体中文](../zh-CN/05-UE-Integration.md) · [Contents](../README.md)

For a first integration, install **LuauFlowCore + LuauFlowActor** and use the [guard](#actor) to follow an intent from script to receipt. Mass projects can start with [entity binding](#mass). See [chapter 06](06-Unity-Integration.md) for GameObjects and Unity Entities.

[1 Install](#install) · [2 Config](#runtime) · [3 Actor](#actor) · [4 Virtual](#virtual)

[5 GAS](#gas) · [6 Mass](#mass) · [7 Rebind](#rebind) · [8 Instances](#instances)

[9 Network](#network) · [10 Tools](#tools) · [11 Package](#cook) · [12 Help](#troubleshooting)

<a name="install"></a>

## 5.1 Requirements, plugin selection and installation

These steps use UE 5.8.3, a Win64 C++ project and the [Core build tools](03-Getting-Started.md#requirements). The [plugin repository](https://github.com/LuauFlow/LuauFlowUEPlugin) contains six plugin directories. Enable the optional ActorGAS, MassStandard and MassActorBridge extensions explicitly when needed.

| Use Case | Required | Opt-in Plugins |
| --- | --- | --- |
| Actor-based NPC / Vehicle AI | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor] |
| Actor + Gameplay Ability System (GAS) | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowActorGAS`][LuauFlowActorGAS] |
| Custom ECS / Lockstep Mass Simulation | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass] |
| Standard UE Mass Crowds (Movement/VAT/Bubble) | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassStandard`][LuauFlowMassStandard] |
| Dynamic Mass Crowd ↔ Full Actor LOD Migration | [`LuauFlowCore`][LuauFlowCore] | [`LuauFlowActor`][LuauFlowActor], [`LuauFlowMass`][LuauFlowMass], [`LuauFlowMassActorBridge`][LuauFlowMassActorBridge] (and optionally [`LuauFlowMassStandard`][LuauFlowMassStandard]) |

### Install and sync

Place [LuauFlow](https://github.com/LuauFlow/LuauFlow), the plugin checkout and the `MyGame` project under one parent. Copy the selected plugin folders directly into `MyGame/Plugins/`. Check that `LuauFlowCore.uplugin` is in `MyGame/Plugins/LuauFlowCore/`. Keep the project’s other plugins. Close any Editor using the plugin and run these commands from the common parent.

```powershell
$plugin = "./MyGame/Plugins/LuauFlowCore"
python LuauFlow/Tools/SyncToUE.py --plugin-dir "$plugin" --build-luau
```

Development mode uses Windows junctions and runs [BuildLuau.py](../../Tools/BuildLuau.py) to install the pinned version. Add `--copy --clean` in CI. To distribute the plugin without a separate Core checkout, build `LuauFlowCompiler` and use [bundle mode](../../Tools/SyncToUE.py) instead.

```powershell
cmake -S ./LuauFlow -B ./LuauFlow/build
cmake --build ./LuauFlow/build --config Release --target LuauFlowCompiler
python LuauFlow/Tools/SyncToUE.py --plugin-dir "./MyGame/Plugins/LuauFlowCore" --bundle --build-luau
```

### Enable project modules

Enable them in `<YourUEProject>.uproject` (example for an Actor-based project):

```json
{
  "Plugins": [
    { "Name": "LuauFlowCore", "Enabled": true },
    { "Name": "LuauFlowActor", "Enabled": true }
  ]
}
```

Add the modules to your game module's `*.Build.cs`:

```csharp
PublicDependencyModuleNames.AddRange(new string[] {
    "Core", "CoreUObject", "Engine",
    "LuauFlowRuntime", "LuauFlowActor"
});
```

Merge those entries into the existing project files. Add `AIModule` if using `AAIController`. Regenerate project files, build the project Editor target and open the project.

<a name="runtime"></a>

## 5.2 Core subsystem, project settings and frame drivers

Open **Project Settings → Plugins → LuauFlow** or configure `ULuauFlowSettings.WorldConfig` in `Config/DefaultLuauFlow.ini`. Use these settings for the guard.

| Field | Example value | Purpose |
|---|---|---|
| `ExecutionPreset` | `UEDefaultReplication` | Run on a standalone or authoritative host |
| `EntryModule` | `@game/Main` | Uses `MyGame/Scripts/Main.luau` under the default root |
| `bEnableCoreRealtime` | `true` | `MoveTo`, `MoveToEntity`, `StopMove` |
| `StepDriverMode` | `DefaultWorldTick` | Advance the default runtime on world tick |

Relative `ScriptRoots` directories resolve from the project root. If you map `game` to `Scripts/Game` explicitly, move the entry and AI subfolder there together and keep the module names. Framework and generated scripts come from `LuauFlowCore/Scripts`. Enable `bEnableCorePresentation` when needed.

### Frame driving and completion

Use `World->GetSubsystem<ULuauFlowSubsystem>()` for the default endpoint. Select one driver per runtime. Register a custom provider with `RegisterStepDriverProvider` before Boot. The selected driver holds a `FLuauFlowStepDriverToken`. Use `ExecuteStep` for normal driving and `SubmitExternalFrame` for external frames. Keep frame numbers increasing and retain the runtime clock across a handoff.

- **Single Completion Authority Entry**: When a host-owned async action finishes, submit its result on the GameThread using the immutable ticket issued at dispatch:
  ```cpp
  Subsystem->SubmitActionDone(Ticket, lf::gen::Core::ActionResult::Succeeded);
  ```
- **Read-Only Queries (`ILuauFlowQueryProvider`)**: Call `FLuauFlowRuntimeBootContext::RegisterQueryProvider` to expose read-only world queries to `LF.query.*` in Luau (e.g., distance checks, team queries, traces). Queries must never mutate world state.
- **Optional `ULuauFlowActionCatalog`**: When `CorePresentation` is enabled, assign a shared `ActionCatalog` asset so Actor and Mass share identical `NameId → uint8 ActionId` mappings.

Include `LuauFlowUEConvert.h` for `LuauFlow::ToUE` and `LuauFlow::FromUE` conversions for `lf::Vec3f`, handles and tickets.

<a name="23-configuring-the-watchdog-in-pie"></a>

### Configuring the watchdog in PIE

Set these optional fields on `FLuauFlowWorldConfig` before `BootWithConfig`. Each budget CVar defaults to `-1` and inherits the World setting. Overrides apply at the next Boot.

| World field | Console variable | Default |
| --- | --- | --- |
| `ScriptWatchdogMs` | `luauflow.watchdog.Ms` | 50 ms for regular frames |
| `BootWatchdogMs` | `luauflow.watchdog.BootMs` | 2000 ms |
| `HotReloadWatchdogMs` | `luauflow.watchdog.HotReloadMs` | 1000 ms |
| `FirstStepWatchdogMs` | `luauflow.watchdog.FirstStepMs` | Resolved regular frame budget |

For a large initial Mass spawn, set `Config.FirstStepWatchdogMs = 1000u;` on the project's existing configuration. Later frames retain the regular limit. Inspect `ULuauFlowSubsystem::GetWorldConfig()` after Boot to see the resolved settings.

Shipping and deterministic worlds disable wall-clock timeouts. The deterministic preset requires a zero master setting. An explicit `ScriptWatchdogMs = 0` disables all phases even if a console override is positive. Setting `luauflow.watchdog.Ms 0` also disables all phases. Zero on a phase-specific setting only disables that phase.

Run `luauflow.watchdog.LogTimings 1` before entering PIE to log successful Boot and HotReload timings in the Output Log. Use `0` to turn these summaries off. Failure diagnostics remain available. For `Watchdog exceeded`, check `Phase` and `Budget`. Boot and HotReload diagnostics also report `Elapsed`, `CurrentModule` and `SlowestModule`. See [load timing fields and timeout behavior](07-Advanced-Topics.md#watchdog).

<a name="actor"></a>

## 5.3 Bind an Actor and run a patrolling guard

Add `ULuauFlowComponent` to a movable Actor with project tick enabled. Set `ScriptModule` to `AI.Guard`, the name used by `HFSM.register`. Leave `RuntimeKey` at 0. This example moves on a clear, flat surface. The executor defines speed modes 1 and 2.

### Entry and behaviour scripts

In `MyGame/Scripts/Main.luau` load the guard and return the framework step and schema table.

```luau
local boot = require("@luauflow/boot")
require("@game/AI/Guard")
return boot
```

Save this complete behaviour module as `MyGame/Scripts/AI/Guard.luau`. `Perceived` uses `Gained` and `Other` to track a target. `Signal` compares the interned `Name` to recognize a recall.

```luau
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Actions = require("@luauflow/actions")
local Scheduler = require("@luauflow/scheduler")
local Core = require("@luauflow-gen/Core.buffer.gen")

local RECALL = LF.name("Recall")
local WALK, RUN = 1, 2
local points = { vector.create(0, 0, 0), vector.create(600, 0, 0), vector.create(600, 600, 0) }

local guard = HFSM.define({
    name = "Guard", initial = "Patrol",
    blackboard = function() return { index = 1, target = 0 } end,
    states = {
        Patrol = {
            on = {
                Perceived = function(ctx, event)
                    if event.Gained and event.Other ~= 0 then
                        ctx.bb.target = event.Other
                        return "Chase"
                    end
                    return nil
                end,
            },
            run = function(ctx)
                while true do
                    local i = ctx.bb.index
                    local result = Actions.moveTo(ctx, points[i], 60, WALK)
                    if result == Core.ActionResult.Succeeded then
                        ctx.bb.index = i % #points + 1
                        Scheduler.wait(ctx, 1.5)
                    else
                        Scheduler.wait(ctx, 0.5)
                    end
                end
            end,
        },
        Chase = {
            on = {
                Perceived = function(ctx, event)
                    if not event.Gained and event.Other == ctx.bb.target then
                        return "Patrol"
                    end
                    return nil
                end,
                Signal = function(_, event)
                    return if event.Name == RECALL then "Patrol" else nil
                end,
            },
            run = function(ctx)
                Actions.moveToEntity(ctx, ctx.bb.target, 120, RUN)
                return "Patrol"
            end,
        },
    },
})
HFSM.register(LF.name("AI.Guard"), guard)
return guard
```

### Execute movement intents

This project executor assumes host completion authority. Give each guard its own instance. `ReadAs` checks the message ID and size. `ReadField` copies nested wire fields into aligned locals. `Tick` retains only copied data and the ticket.

```cpp
#include "GameFramework/Actor.h"
#include "LuauFlowActorInterfaces.h"
#include "LuauFlowActorSubsystem.h"
#include "LuauFlowComponent.h"
#include "LuauFlowUEConvert.h"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"

class FGuardExecutor final : public ILuauFlowActorIntentExecutor
{
    using Result = lf::gen::Core::ActionResult;
    TWeakObjectPtr<ULuauFlowComponent> Source;
    TOptional<FLuauFlowActionTicket> Active;
    FVector Goal = FVector::ZeroVector;
    uint64 TargetId = 0;
    float Radius = 0, Speed = 0;

    void Finish(Result Outcome)
    {
        if (!Active.IsSet()) return;
        const auto Ticket = Active.GetValue();
        Active.Reset();
        if (auto* C = Source.Get()) C->SubmitActionDone(Ticket, Outcome);
    }

public:
    bool SupportsIntent(uint16 Id) const override
    {
        using namespace lf::gen::CoreRealtime;
        return Id == MoveTo::MessageId || Id == MoveToEntity::MessageId ||
               Id == StopMove::MessageId;
    }

    bool ExecuteIntent(FLuauFlowHandle H, ULuauFlowComponent* C,
        const lf::MessageView& Msg, const FLuauFlowActionTicket* Ticket) override
    {
        using namespace lf::gen::CoreRealtime;
        if (!C || C->GetHandle() != H) return false;
        if (Msg.MessageId == StopMove::MessageId)
        {
            Finish(Result::Cancelled);
            return true;
        }
        if (!Ticket || Ticket->GetHandle() != H || Active.IsSet()) return false;

        if (auto Move = Msg.ReadAs<MoveTo>())
        {
            lf::Vec3f Position{};
            if (!Msg.ReadField(offsetof(MoveTo, Goal), Position)) return false;
            Goal = LuauFlow::ToUE(Position);
            TargetId = 0;
            Radius = Move->AcceptRadius;
            Speed = Move->SpeedMode == 2 ? 520.f : 220.f;
        }
        else if (auto Follow = Msg.ReadAs<MoveToEntity>())
        {
            lf::Handle Target{};
            if (!Msg.ReadField(offsetof(MoveToEntity, GoalEntity), Target)) return false;
            TargetId = Target.GetEntityId();
            if (!TargetId) return false;
            Radius = Follow->AcceptRadius;
            Speed = Follow->SpeedMode == 2 ? 520.f : 220.f;
        }
        else return false;

        Source = C;
        Active = *Ticket;
        return true;
    }

    void Tick(float DeltaSeconds)
    {
        if (!Active.IsSet()) return;
        auto* C = Source.Get();
        if (!C || !C->GetOwner()) { Finish(Result::Failed); return; }
        if (TargetId)
        {
            auto* Actors = ULuauFlowActorSubsystem::Find(C->GetWorld(), C->GetBindingRuntimeKey());
            AActor* Target = Actors ? Actors->ResolveActorByEntityId(TargetId) : nullptr;
            if (!IsValid(Target)) { Finish(Result::Failed); return; }
            Goal = Target->GetActorLocation();
        }
        AActor* Owner = C->GetOwner();
        const FVector From = Owner->GetActorLocation();
        if (FVector::Dist(From, Goal) <= Radius) { Finish(Result::Succeeded); return; }
        const auto Ticket = Active.GetValue();
        const auto Next = FMath::VInterpConstantTo(From, Goal, DeltaSeconds, Speed);
        FHitResult Hit;
        const bool Moved = Owner->SetActorLocation(Next, true, &Hit);
        if (Active.IsSet() && Active->GetToken() == Ticket.GetToken() &&
            Active->GetRuntimeId() == Ticket.GetRuntimeId() && Active->GetHandle() == Ticket.GetHandle() &&
            Active->GetStartEpoch() == Ticket.GetStartEpoch() && (!Moved || Hit.bBlockingHit))
            Finish(Result::Failed);
    }

    void CancelAction(FLuauFlowHandle H, ULuauFlowComponent*, uint32 Token) override
    {
        if (Active.IsSet() && Active->GetHandle() == H && Active->GetToken() == Token)
            Active.Reset();
    }

    void OnEntityUnbinding(FLuauFlowHandle, ULuauFlowComponent*) override
    {
        Active.Reset();
        Source.Reset();
    }

    void HandleRequestDespawn(FLuauFlowHandle, ULuauFlowComponent* C, uint8) override
    {
        if (C && C->GetOwner()) C->GetOwner()->Destroy();
    }
};
```

### Connect the executor to the project Actor

The following are project integration fragments. Give the Actor a `TSharedPtr<FGuardExecutor> GuardExecutor` member and point `FlowComponent` at its component. Bind before automatic registration, for example in the Actor’s `PostInitializeComponents`. Leave `bAutoRegisterOnBeginPlay` enabled.

```cpp
// PostInitializeComponents, after Super
GuardExecutor = MakeShared<FGuardExecutor>();
FlowComponent->BindIntentExecutor(GuardExecutor);

// Tick, after Super
if (GuardExecutor.IsValid()) GuardExecutor->Tick(DeltaSeconds);
```

Alternatively, register a factory by `ExecutorId` with `ULuauFlowActorSubsystem::RegisterExecutorFactory` before binding. The project retains and ticks the executor it creates.

1. Start PIE and watch the guard visit three points. Choose a target Actor already bound to the same instance. From the project’s GameThread perception callback call `FlowComponent->PostPerceived(Target, 0, true)`. The guard interrupts patrol and starts chasing.
2. On loss of sight call `PostPerceived(Target, 0, false)` or use `PostSignal(TEXT("Recall"))`. The guard cancels the matching token and resumes patrol. Check the `lf::BufferStatus` returned by each call.
3. For `AAIController` integration, the project supplies pathfinding and completion delegates. Associate each request ID with the ticket copied at dispatch. Return `false` on rejection. Once accepted, submit one terminal result on the GameThread. `StopMove` ends a live move with `Cancelled`. Script cancellation revokes completion rights, so `CancelAction` only stops matching work. Remove delegates before pooling or unbinding and ignore stale callbacks.

**Optional Presentation Mirror**: When `CorePresentation` is enabled, use `ULuauFlowComponent`'s replicated 16-byte `FLuauFlowSyncedState` with `ULuauFlowAnimInstance` and `ULuauFlowActionSet` to drive AnimBP states and Montages.

<a name="virtual"></a>

## 5.4 Virtual script bindings

For a non-Actor UObject, keep a strong reference to a `ULuauFlowScriptBinding`, for example a `UPROPERTY` on a wave director. GAS script tasks use this path too.

1. On the GameThread set `RuntimeKey`, `ScriptModule`, `SpawnFlags`, `Seed` and assign your `ILuauFlowVirtualIntentExecutor` to `Executor`. Call `Start(World)` and check the result.
2. Send events with `PostSignal` or `PostMessage`. The runtime’s Virtual router finds bindings by logical handle and can coexist with a custom dispatcher. Retain the original ticket for completion.
3. Clear work and delegates on `Stop()` or `OnRuntimeUnavailable`. Boot failure, fault, reset or world teardown invalidates the binding. Before reuse call `ResetForRebind()` at a safe boundary and check success.

<a name="gas"></a>

## 5.5 ActorGAS and synchronous numeric formulas

Enable `LuauFlowActorGAS`. Choose `@luauflow-actor-gas/boot` as the entry or enable the integration on the corresponding `ULuauFlowGASSubsystem` before Boot. In a project entry, load [GAS boot](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Scripts/boot.luau) first, then load behaviours and return the boot table. Use ability tasks and synchronous formulas on authoritative, non-deterministic runtimes.

### Actor GAS Bridge (`ULuauFlowGASSubsystem` & `ULuauFlowGASBridge`)
- Map Luau intents to `UGameplayAbility` activation by `GameplayTag`, automatically submitting `Succeeded` / `Cancelled` / `Failed` via the stored `FLuauFlowActionTicket` when the ability finishes or cancels.
- Forward selected `GameplayTag` changes into Luau `Inbound` events so HFSMs can orchestrate combos and interrupts without coupling scripts to `UAbilitySystemComponent`.

### Ability Script Orchestration (`UAbilityTask_RunLuauScript`)
- Exposed to both Blueprints (`Run Luau Script`) and C++ (`UAbilityTask_RunLuauScript::RunLuauScript`), sharing `LuauFlowRuntime`'s `ULuauFlowScriptBinding` infrastructure.
- Each ability activation spawns an isolated `Virtual` script instance, delivers `AbilityScriptStarted` (carrying caster, target, `ParamTag`, `Magnitude`, `TargetSlotCount`, and `CustomScalars: map<name, f32>`), and listens for `AbilityScriptFinished` to broadcast `OnCompleted` / `OnFailed` / `OnCancelled`.
- Automatically cancels in-flight actions, revokes binding identity `(RuntimeId, Handle)`, and cleans up on Ability end/cancel, Runtime fault, or World reset so Abilities never hang.

### Source/Target GameplayEffect Application (`ApplyEffectToTarget`, `0x1284`)
- Retains existing self-apply `ApplyEffect` semantics while adding an awaitable `ApplyEffectToTarget` intent ([`ActorGAS.buffer.yaml`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml) / [`@luauflow-actor-gas/gas`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Scripts/gas.luau)):
  - **`EffectTarget` (`oneof`)**: Either `Entity` (`handle`, `required: true`, automatically visited by generated `VisitHandles`) or `Slot` (`u16`, 1-based index into the flattened, hole-preserving `FGameplayAbilityTargetDataHandle` slot table—max 32 slots—allowing abilities to affect ASC-only Actors without LuauFlow entities).
  - **Pooled-Actor & Authority Safety**: Captured slots snapshot `(RuntimeId, Handle, HostEpoch)` for targets with `ULuauFlowComponent` so pooled/rebound Actors are rejected (`Failed`); both Actor and Ability paths enforce source ASC authority before creating specs.
  - **Context & Dynamic `SetByCaller`**: Ability activations `Duplicate()` `Ability->MakeEffectContext(...)` (preserving `Instigator`, `EffectCauser`, `Ability`, and `SourceObject`), attach the slot's copied `FHitResult` when present, apply whitelisted `SetByCaller: map<name, f32>` (up to 64 entries), and map `AppliedHandle.WasSuccessfullyApplied()` to `ActionDone` (`Succeeded` for Instant/Duration/Periodic; `Failed` when blocked by Immunity or Application Tags).

### Synchronous Luau Execution Calculations (`ULuauFlowGameplayEffectExecutionCalculation`)
- Abstract, `Blueprintable` subclass of `UGameplayEffectExecutionCalculation` with **strictly read-only CDO configuration** (zero mutable runtime state on the CDO):
  - Configure `FormulaModulePath`, ordered multi-source `TArray<FLuauFlowExecutionInput>` (`CapturedAttribute`, `SetByCallerTag`, `SpecMeta [Level/StackCount/Period]`, `Constant`), `OutputAttribute`, `OutputModifierOp`, `bClampOutput` / `MinOutput` / `MaxOutput`, and optional `SafepointBudgetOverride`.
  - Override `GatherCustomInputs(const FGameplayEffectCustomExecutionParameters&, TArray<double, TInlineAllocator<16>>& InOutInputs) const` (with `CustomInputCount`) to append arbitrary custom numeric inputs—and declare additional captures directly in `RelevantAttributesToCapture` (preserved and deduplicated across `RebuildAttributeCaptures()`).
- Register native or Blueprint Calculation classes before World boot via `ULuauFlowGASSubsystem::RegisterExecutionCalculation(...)`. Multiple Calculations can share one compiled formula module with distinct safepoint budgets; handles are cached per `(RuntimeId, CalculationClass)` to support concurrent multi-PIE worlds.
- At execution time, `Execute_Implementation` resolves `UWorld*` from `TargetASC->GetWorld()`, enforces the authority gate at entry (skipping predicting clients), respects GAS attribute snapshot & periodic semantics, evaluates synchronously in `{Idle, Dispatching}` windows, and emits zero modifiers on error/budget-exceeded/NaN/OOM while keeping subsequent frames healthy.

- **Opt-In Synchronous Numeric Formula Bridge**: Enable `FLuauFlowWorldConfig::bEnableNumericFormulaEval` (mutually exclusive with `bDeterministicExecution`) and set `NumericFormulaSafepointBudget`, register formula modules during boot, and invoke `ULuauFlowSubsystem::EvaluateNumericFormula(...)` during `{Idle, Dispatching}` windows (profiled under `STAT_LuauFlow_NumericEval`). See [numeric evaluation](07-Advanced-Topics.md#numeric).

<a name="mass"></a>

## 5.6 Mass and MassStandard

### Minimal ECS Binding (`LuauFlowMass`)

`LuauFlowMass` stays strictly minimal—it never attaches standard Mass movement, VAT, or Replication Bubbles automatically:
1. Add `UMassLuauFlowTrait` to your Entity Config asset and set the runtime key, script and executor in Config.
2. Register your `ILuauFlowMassIntentExecutor` with `ULuauFlowMassSubsystem`:
   - Declare all accessed Fragments in `RegisterFragmentAccess(FLuauFlowMassAccessRegistry&)` (frozen and deduplicated at boot, distinguishing Direct vs. Indirect access).
   - Apply intent changes inside `ExecuteIntent(Context, LogicalHandle, OptionalVisualEntity, Message, OptionalTicket)`, deferring structural changes via `Context.CommandBuffer`.
3. Set `FLuauFlowWorldConfig::StepDriverMode` to `MassPhase` to drive steps from Mass (or keep `ExternalLogicFrame` for custom simulation loops).
4. Off-thread Mass processors enqueue events via thread-safe `InboundStaging`, which merges cleanly on the GameThread.

### Standard Mass Extension (`LuauFlowMassStandard`)

For turnkey UE Mass movement, VAT presentation, and per-client Replication Bubbles:
- Enable `LuauFlowMassStandard` in `.uproject`.
- Add standard traits (e.g., `UMassLuauFlowStandardMoveTrait`) to Entity Configs that want standard Mass behavior.
- Standard processors **only match entities that explicitly opt in**, leaving minimal custom-simulation Mass entities untouched in the same World.

`UMassLuauFlowPresentationTrait` defaults to five floats. The first three hold row, start time and play rate. The last two each store 16 bits of StateFlags. Match the material to the layout. The [plugin guide](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/README.md) describes legacy precision.

For several externally driven logical steps in a render frame, submit each step at a GameThread fence outside Mass processing. Finish producers, flush structural changes and refresh bindings before the next step.

<a name="rebind"></a>

## 5.7 Actor ↔ Mass handoff

Enable `LuauFlowMassActorBridge` to explicitly rebind live entities between Mass and Actors through `ULuauFlowMassActorBridgeSubsystem`:

- **Zero link dependency on `LuauFlowActor`**: Communicates with Actors strictly through the `UINTERFACE ILuauFlowMigrationTarget` in `LuauFlowRuntime`.
- **Preserves Identity & Blackboard**: Keeps the low 48-bit `EntityId` and Luau `ctx.bb` intact while incrementing `HostEpoch` so stale completions from the old host are automatically discarded.
- **In-Flight Action Handoff (`MigrationHandoffPolicy`)**: Controlled per executor via `GetMigrationHandoffPolicy`:
  - `Cancel` (default): Cancels the old host's active action.
  - `Reemit`: Re-emits the current intent to the new host (multiple rebinds in one frame coalesce into a single re-emit to the final host).
  - `ContinueExisting`: If the new host executor returns `true` from `CanAcceptContinuedTicket`, Runtime atomically issues a replacement ticket with the new Handle and `NewEpoch` via `NotifyMigrationTicketIssued` / `OnMigrationTicketIssued`.

Both endpoints must belong to the same runtime. Drain staged receipts first. Preserve accepted terminal results for the next step and issue replacement tickets only for live host work that will continue. Replacing a visual shell alone leaves its logical binding intact.

<a name="instances"></a>

## 5.8 Create, bind and manage multiple runtimes

At a safe GameThread boundary, obtain the default subsystem with `World->GetSubsystem<ULuauFlowSubsystem>()`. This project helper takes the [guard configuration](#runtime) and sets a separate entity limit for key 7. `CreateRuntime` reserves an unbooted context. Register its configuration callback before starting it. The default configuration delegate only serves key 0.

```cpp
#include "LuauFlowSubsystem.h"

bool StartSecondWorld(ULuauFlowSubsystem& Registry, const FLuauFlowWorldConfig& Config)
{
    auto* Instance = Registry.CreateRuntime(7);
    if (!Instance) return false;
    Instance->OnConfigureRuntimeDelegate.AddLambda([](FLuauFlowRuntimeBootContext& Context)
    {
        lf::RuntimePolicy Policy;
        Policy.Limits.MaxEntities = 256;
        if (!Context.SetPolicy(Policy))
            Context.RejectConfiguration(TEXT("Invalid world policy"));
    });
    if (Instance->BootWithConfig(Config)) return true;
    Registry.DestroyRuntime(7);
    return false;
}
```

After startup use `FindRuntime(7)` to look up the instance. Use `RestartRuntime(7)` to restart or `DestroyRuntime(7)` to release it. Check the result and verify that host work has completed if an operation fails.

- Set the matching key on components, Virtual bindings and Mass traits. GAS resolves the owning Actor. Mass freezes fragment permissions for the processing graph. Adding a runtime cannot widen that graph.
- Reset or destroy on the game thread outside Mass processing. If producers are active, retry at a legal barrier. Unbind a host before creating a new entity in another runtime. Actor to Mass `Rebind` stays within one instance.

Key 0 is the default. Stop if an explicit lookup fails. Store the RuntimeId with references across runtimes and reacquire bindings after restart. See [identity and tickets](07-Advanced-Topics.md#identity).

Subscribe to `OnRuntimeUnavailableDelegate` on the target context and retire work for the old RuntimeId. Reasons include `BootFailed`, `Faulted`, `Reset` and `WorldTeardown`. Boot failure before ID assignment reports 0.

<a name="network"></a>

## 5.9 Network configuration and execution presets

`FLuauFlowWorldConfig` applies the `ExecutionPreset`, applies explicit overrides and validates the result. These are the initial values on all five axes.

| `ExecutionPreset` | `VMNodePolicy` | `EntitySpawnPolicy` | `StepDriverMode` | `bDeterministicExecution` | `CompletionAuthority` |
|---|---|---|---|---|---|
| `UEDefaultReplication` | `AuthorityOnly` | `HostLifecycleAuto` | `DefaultWorldTick` | `false` | `HostExecutor` |
| `ExternalSimulation` | `AuthorityOnly` | `ExternalCommandOnly` | `ExternalLogicFrame` | `false` | `ProjectSimulation` |
| `CoreDeterministic` | `AllSimulationNodes` | `ExternalCommandOnly` | `ExternalLogicFrame` | `true` | `CoreDeterministicSim` |

In default replication a pure client is Passive. Projects can select `MassPhase` for Mass-driven steps. An external simulation supplies spawn commands and results. For Core lockstep set a positive integer `FixedDtMs` and match seeds, schemas and action catalogs. Use stable RuntimeKeys across peers. See [completion authority](07-Advanced-Topics.md#authority).

<a name="tools"></a>

## 5.10 UE Editor tools

Use **Tools → LuauFlow** in the Editor. The `LuauFlowEditor` module loads only for Editor targets.

A world subsystem can call `ObserveInstances` on the default LuauFlow subsystem during initialization. It subscribes first, then calls the add delegate for each existing key in order, starting at 0. Bind once per runtime object and release both delegate handles when the host shuts down. After a key is destroyed, discard its tickets. A replacement has a new RuntimeId. If the Output Log reports missed Boot configuration, restart that runtime at a safe frame boundary to register the missing host capabilities.

In PIE, use `luauflow.PIEInstance 0` and `luauflow.RuntimeKey 7` before debugging, exporting types or reloading. PIE index `-1` considers all eligible worlds. DAP attaches to one of them, so select an explicit PIE index for multiple worlds.

| Menu or entry | Procedure and expected result |
|---|---|
| **Generate Buffer Protocols** / **Validate Protocols (--check)** | Generate after changing YAML and verify outputs against the [protocol definitions](03-Getting-Started.md#protocols). |
| **Sync Native Core to UE** | Appears when the Editor can locate `SyncToUE.py`. Rebuild affected C++ modules at a safe build boundary. |
| **Export Luau Type Definitions** | Export after registering queries on the selected PIE instance. Inspect `Saved/LuauFlow/luauflow.d.luau`, `.luaurc` and `.vscode/settings.json`, then check aliases and query signatures in VS Code. |
| **Run Luau Static Type Check** | Install `luau-lsp` and run analysis with the project aliases. Inspect the Output Log. |
| **Hot Reload Scripts** | The Editor watches scripts with a debounce of about 150 ms. Alternatively use `luauflow.reload` or target a module with `luauflow.reload @game/AI/Guard`. |
| **Enable DAP Debugger** | Off by default. Enable with `luauflow.dap.Enable 1`, attach a TCP DAP client from VS Code to `127.0.0.1:4711` and use `luauflow.dap.Port` for another port. Set breakpoints, step and inspect the stack, locals, `ctx.bb` and upvalues. |
| **Tools → Visual Logger** | Record PIE and inspect `LogLuauFlowVis` for transitions, 3D intent markers, cancellation and action results. For example, `luauflow.vislog.FilterEntity 42` focuses on entity 42. |

For non-deterministic reloads, Core rebuilds affected reverse dependencies and validates candidates in isolation. On success it migrates active machines with their blackboards. Syntax, initialization or SchemaHash failures keep the previous modules. Changes to registered formulas return `HotReloadStatus::RestartRequired` and require a restart. For slow startup or reload enable [watchdog timing logs](#23-configuring-the-watchdog-in-pie).

<a name="cook"></a>

## 5.11 Compile bytecode, cook and ship

Cooked projects read `.luauc` files from `Content/LuauFlowBytecode`. First add the following UFS directory to the packaging settings in `Config/DefaultGame.ini`. Keep existing entries. [CompileScripts.py](../../Tools/CompileScripts.py) checks for this rule before compilation.

```ini
[/Script/UnrealEd.ProjectPackagingSettings]
+DirectoriesToAlwaysStageAsUFS=(Path="LuauFlowBytecode")
```

Prepare `luau-lsp` and build `LuauFlowCompiler` as shown in [setup](#install). Keep the project’s `.luaurc` aliases aligned with custom `ScriptRoots`. From the same parent directory as setup, run one of the following commands.

```powershell
python LuauFlow/Tools/CompileScripts.py --project ./MyGame
```

If one distribution contains a deterministic runtime and a separate non-deterministic runtime using a damage formula, supply the existing formula module.

```powershell
python LuauFlow/Tools/CompileScripts.py --project ./MyGame --deterministic --numeric-formula "@game/Formulas/Damage"
```

Verify the staged alias paths after Cook. Deterministic bytecode uses `deterministic_verified.manifest` or `det_verified.manifest`. Numeric formulas use `numeric_verified.manifest`. Ship the manifests with the bytecode from the same compilation. Determinism and synchronous numeric formulas are mutually exclusive within one runtime. Use `-LuauFlowBytecodeOnly` to check staging in an uncooked environment.

<a name="troubleshooting"></a>

## 5.12 Troubleshooting

- **Module missing at Boot.** Check `EntryModule`, `ScriptRoots`, case, the entry return value and synced plugin files.
- **Entity does not move.** Confirm the local VM runs. Inspect `ScriptModule`, `ExecutorId`, `bEnableCoreRealtime`, binding order and Actor tick.
- **Reload or breakpoints hit a different instance.** Select both the PIE instance and the RuntimeKey first.
- **Cooked startup fails.** Check the staged UFS directory and verification manifests. Match the compiler and runtime versions.

---

[Previous · Luau Scripting](04-Luau-Scripting.md) · [Contents](../README.md) · [Next · Unity Integration](06-Unity-Integration.md)

[LuauFlowCore]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore
[LuauFlowActor]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor
[LuauFlowMass]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass
[LuauFlowActorGAS]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS
[LuauFlowMassStandard]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard
[LuauFlowMassActorBridge]: https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge

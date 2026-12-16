# 04 · Luau Scripting

**English** · [简体中文](../zh-CN/04-Luau-Scripting.md) · [Contents](../README.md)

[Aliases](#aliases) · [HFSM](#hfsm) · [Scheduler](#scheduler) · [Actions](#actions) · [Formulas](#formulas) · [Allocation](#practices)

<a name="aliases"></a>

## 4.1 Module Aliases & `--!strict`

`@game` selects a project script root. UE maps `@game/AI/Guard` to `Scripts/AI/Guard.luau` by default. Unity resolves the same name to `Assets/StreamingAssets/LuauFlow/Scripts/Game/AI/Guard.luau`. The editor uses `.luaurc` for analysis. The host script source resolves modules at runtime. See [UE tools](05-UE-Integration.md#tools) and [Unity script roots](06-Unity-Integration.md#world).

| Alias | Purpose |
| --- | --- |
| [`@luauflow/core`](../../Scripts/LuauFlow/core.luau) | Core utilities: `LF.name()`, `LF.entity()`, `LF.now()`, `LF.frame()`, `LF.dt()`, `LF.emitSignal()`, `LF.requestDespawn()`, `LF.query.*`, `LF.log()` |
| [`@luauflow/hfsm`](../../Scripts/LuauFlow/hfsm.luau) | Declarative Hierarchical Finite State Machine (`HFSM.define`, `HFSM.register`, `HFSM.transition`, `HFSM.post`) |
| [`@luauflow/scheduler`](../../Scripts/LuauFlow/scheduler.luau) | Pooled coroutine scheduler & async action waiting (`Scheduler.runAction`, `Scheduler.startAction`, `Scheduler.wait`, `Scheduler.waitFrames`, `Scheduler.waitEvent`) |
| [`@luauflow/actions`](../../Scripts/LuauFlow/actions.luau) | Generic movement helpers (`Actions.moveTo`, `Actions.moveToFixed`, `Actions.moveToEntity`, `Actions.startMove`, `Actions.stopMove`) |
| [`@luauflow/presentation`](../../Scripts/LuauFlow/presentation.luau) | Optional 16-byte presentation state mirror (`Mirror.setFlag`, `Mirror.setStance`, `Mirror.setLookAt`, `Mirror.playAction`) |
| [`@luauflow/det/fx`](../../Scripts/LuauFlow/det/fx.luau) | Deterministic 53-bit fixed-point math (`SCALE = 10000`) |
| [`@luauflow/det/ordered`](../../Scripts/LuauFlow/det/ordered.luau) | Deterministic ordered table iteration |
| [`@luauflow-gen/*`](../../Scripts/Generated) | Generated protocol codecs from [`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py) (`Core.buffer.gen`, `CoreRealtime.buffer.gen`, `CorePresentation.buffer.gen`, etc.) |
| `@game/*` | Project behaviour modules resolved by the host |

---

<a name="hfsm"></a>

## 4.2 HFSM (Hierarchical Finite State Machine)

### Defining & Registering Machines

Define machines with `HFSM.define` and register them with `HFSM.register(LF.name("..."), machine)`:

- **Hierarchy (`children` + `initial`)**: Unhandled events bubble up to parent states; parent `enter` / `exit` hooks run only when crossing subtrees.
- **State hooks**:
  - `enter(ctx, fromPath?)`: Runs synchronously on entry.
  - `run(ctx) -> string?`: Runs inside a pooled coroutine; returning a target state path (e.g., `"Combat.Idle"`) triggers an automatic transition.
  - `exit(ctx)`: Runs synchronously on exit; the scheduler automatically cancels any in-flight async action and emits `CancelAction`.
  - `on = { [eventName] = "TargetPath" | function(ctx, payload) -> string? }`: Declarative event transitions or handlers.
- **Blackboard factory (`blackboard`)**: **Prefer a factory function** `blackboard = function(ctx) return { ... } end` so entities never share mutable nested tables.

```lua
--!strict
local HFSM = require("@luauflow/hfsm")
local LF = require("@luauflow/core")

local Machine = HFSM.define({
    name = "AlertUnit",
    initial = "Alive",
    blackboard = function()
        return { hp = 100, alertLevel = 0 }
    end,
    states = {
        Alive = {
            initial = "Idle",
            on = {
                Killed = "Dead", -- Shared by all child states
            },
            children = {
                Idle = {
                    on = { NoiseHeard = "Alive.Investigate" },
                },
                Investigate = {
                    enter = function(ctx) ctx.bb.alertLevel = 1 end,
                    exit = function(ctx) ctx.bb.alertLevel = 0 end,
                    on = { AllClear = "Alive.Idle" },
                },
            },
        },
        Dead = {
            enter = function(ctx)
                LF.requestDespawn(ctx, 1)
            end,
        },
    },
})

HFSM.register(LF.name("AI.AlertUnit"), Machine)
```

### Posting Internal Events

Use `HFSM.post(ctx, "EventName", payload)` to enqueue an internal event for the current entity safely without reentrant state corruption. Each post copies its payload by value. Handlers may use the snapshot for the duration of the callback. A waiter receives a separate copy and should save anything it needs before waiting again. In a deterministic VM supply ordered fields for every dictionary. Use children for named fields and element for dense array items. Ordinary VMs also accept dictionaries without a description. Cycles, buffers and functions are rejected. Reuse descriptions created at module load time.

```luau
local fields = {"item", "list"}
local item = {fields = {"value"}}
local shape = {children = {item = item, list = {element = item}}}
local function send(ctx, payload)
    HFSM.post(ctx, "Changed", payload, fields, shape)
end
```


---

<a name="scheduler"></a>

## 4.3 Coroutine Scheduler & Async Actions

`@luauflow/scheduler` is completely decoupled from presentation and provides generic **"emit intent → await completion → cancel on exit"** orchestration:

- `Scheduler.wait(ctx, seconds)`: Suspends for `seconds` on the logical clock.
- `Scheduler.waitFrames(ctx, frames)`: Suspends for an exact number of logic frames (recommended for deterministic mode).
- `Scheduler.waitEvent(ctx, eventName, timeout?)`: Waits for an event or optional timeout; returns a private snapshot of the event payload table (safely isolating extended-type `repeated`/`map`/`oneof` payloads across multiple waiters in the same frame) or `nil`.
- `Scheduler.runAction(ctx, emitFn, reemitFn?, a1, a2, a3, a4)`: Emits an async intent and yields until `ActionDone`, returning `(result, token)`.
  - If writing to the `Outbound` buffer fails (exceeds `MaxBufferBytes`), it **immediately returns `Core.ActionResult.Failed`** and never hangs.
  - Exiting or interrupting the state automatically emits `CancelAction` and rejects late completions for the old `ActionToken`.
  - Pass arguments via `a1..a4` into a module-level static `emitFn` to avoid allocating closures on every call.
- **Reliable Terminal Delivery**: Entities that report a terminal completion message (such as `AbilityScriptFinished` for `UAbilityTask_RunLuauScript`) use a lazily allocated per-entity terminal slot that automatically retries on subsequent frames if the Outbound buffer is temporarily full, and emits a fallback failure result if the entity coroutine faults.

### Zero-GC Custom Async Action Pattern

This fragment uses a fixed-size [CoreRealtime](../../Protocols/CoreRealtime.buffer.yaml) message. The project interprets speed mode `1`. Define the emitter at module scope and pass only the action parameters from the state coroutine.

```luau
local Scheduler = require("@luauflow/scheduler")
local Wire = require("@luauflow/wire")
local RT = require("@luauflow-gen/CoreRealtime.buffer.gen")

local function emitMove(ctx, token, goal, radius)
    return RT.write_MoveTo(Wire.out, ctx.id, token, goal, radius, 1)
end

local function move(ctx, goal, radius)
    local result = Scheduler.runAction(ctx, emitMove, emitMove, goal, radius)
    return result
end
```

---

<a name="actions"></a>

## 4.4 Movement & Optional Presentation Mirror

### `@luauflow/actions` (Requires `CoreRealtime` or `CoreDeterminism`)

- `Actions.moveTo(ctx, goalVec3, acceptanceRadius, speedMode?)`: Real-time vector movement.
- `Actions.moveToFixed(ctx, fx, fy, fz, radiusFx, speedMode?)`: Deterministic fixed-point movement.
- `Actions.moveToEntity(ctx, targetEntityId, acceptanceRadius, speedMode?)`: Follow/chase a target entity.
- `Actions.stopMove(ctx)`: Cancels active movement (the completion authority reports `Cancelled`).

### `@luauflow/presentation` (Optional, Requires `CorePresentation`)

If your project uses the default presentation protocol (e.g., animation state machines or ECS VAT rendering — AnimBP / Mass VAT in UE):

Intern `local ATTACK = LF.name("Attack_Light")` at module load and register that name in the action catalog. When a LookAt target disappears, the mirror clears its reference and marks the snapshot dirty again. Required action targets still undergo validity checks.

- `Mirror.setFlag(ctx, Mirror.Flags.Moving, true)`: Toggle a state bitflag.
- `Mirror.setStance(ctx, stanceEnum)`: Update stance enum.
- `Mirror.setLookAt(ctx, targetEntityId)`: Set look-at target entity.
- `Mirror.playAction(ctx, ATTACK, 1000)`: Emit a `PlayAction` intent while updating `SyncedState.ActionId` and incrementing `ActionCounter` (`1000` = 1.0x play rate).

Updates mark the entity dirty and flush once at frame end as a 16-byte POD `SetSyncedState` message. On Object ↔ ECS rebind (e.g., UE Actor ↔ Mass), the mirror baseline resets per `(EntityId, HostEpoch)` so the new host always receives an initial snapshot.

---

<a name="formulas"></a>

## 4.5 Pure Numeric Formula Modules (Opt-In Sync Evaluation)

When a non-deterministic authoritative world enables synchronous numeric formula evaluation (e.g., for GAS `ULuauFlowGameplayEffectExecutionCalculation`), formula modules must return a single pure Luau function accepting numeric inputs and returning one finite `number`:

```lua
--!strict
return function(baseDamage: number, attackPower: number, targetArmor: number): number
    local raw = baseDamage + attackPower * 1.25
    local mitigation = math.clamp(targetArmor / (targetArmor + 100), 0, 0.75)
    return math.max(0, raw * (1 - mitigation))
end
```

- **Strict sandbox**: Formulas execute interpreted inside an isolated read-only Luau thread with no `_G` fallback. Only the read-only `math` subset (`abs`, `min`, `max`, `clamp`, `floor`, `ceil`, `sqrt`) is exposed; `require`, `LF`, `coroutine`, `buffer`, `debug`, `os`, `math.random`, mutable upvalues, and `yield` are forbidden and rejected at compile time by the formula AST whitelist.
- **Hot reload**: Editing a registered numeric formula module returns `HotReloadStatus::RestartRequired` rather than hot-swapping in place.

---

<a name="practices"></a>

## 4.6 Zero-GC & Best Practices

To keep steady-state Luau allocations **< 1 KB/frame**:

1. **Intern names at load time**: Cache `local NAME_X = LF.name("X")` at module scope; never concatenate strings inside `run` loops or event handlers.
2. **Avoid hot-path tables `{}` and closures**: Reuse fields on `ctx.bb`, and pass arguments through `Scheduler.runAction(ctx, staticEmit, nil, arg1, arg2)`.
3. **Never share mutable default tables**: Always use a factory function for `blackboard` when it contains nested tables.
4. **Follow determinism rules when enabled**: Under `DeterministicExecution`, avoid generalized `for..in` loops (use `ipairs` or `@luauflow/det/ordered`), `^` exponentiation, non-integer float literals, and `os.*` / `math.random` (use `LF.det.rand*` and `@luauflow/det/fx`).

See the [UE guard](05-UE-Integration.md#actor), [Unity cube](06-Unity-Integration.md#object) and [numeric formula host](07-Advanced-Topics.md#numeric).

---

[Previous · Getting Started](03-Getting-Started.md) · [Contents](../README.md) · [Next · Unreal Engine Integration](05-UE-Integration.md)

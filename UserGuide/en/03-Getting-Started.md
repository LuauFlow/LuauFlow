# 03 · Getting Started

**English** | [简体中文](../zh-CN/03-Getting-Started.md) | [Table of Contents](../README.md)

---

## 1. Prerequisites

| Tool | Requirement | Purpose |
| --- | --- | --- |
| **C++20 Compiler** | Windows with MSVC ABI, Linux with GCC or Clang | Build `LuauFlow/` Core and UE plugins |
| **CMake** | 3.28+ | Standalone build & testing of `LuauFlow/` Core |
| **Python** | 3.10+ (3.12+ recommended) | Buffer code generator, Luau build script, UE bundling |
| **Unreal Engine** | 5.8+ (source or launcher build) | UE plugins only. We also target compatibility with UE 5.4–5.7. |
| **.NET** | SDK 10 and runtime 8 | Protocol tests target net10.0, other host tests target net8.0. The SDK libraries target netstandard2.1 |
| **Unity** | 6000.3.18f1 or Core / Object on 2022.3.14f1 | Git UPM users can go directly to [07 · Unity Integration](./07-Unity-Integration.md). Unity Entities 1.3.14 requires 2022.3.20f1 or later |
| **luau-lsp** | 1.70.1 (optional) | Static type checking & autocomplete in VSCode |

---

## 2. Build & Test the Standalone Core

To verify the engine-agnostic core or embed LuauFlow into a custom C++ project:

```powershell
# 1. Clone the core repository
git clone https://github.com/LuauFlow/LuauFlow
cd LuauFlow

# 2. Verify built-in protocols (Core / CorePresentation / CoreRealtime / CoreDeterminism)
python Tools/LuauFlowBufferGen.py --scan Protocols --check

# 3. Configure, build, and run headless C++20/Luau tests (fetches pinned Luau 0.750 automatically)
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# 4. (Optional) Run Python generator tests and C# .NET Standard 2.1 wire tests
pytest Tools/tests
dotnet test csharp/LuauFlow.Protocol.Tests
```

---

## 3. Integrate into an Unreal Engine Project

### Step 1: Clone the UE Plugin Repo & Sync Core / Precompiled Luau

Clone the companion **[LuauFlowUEPlugin](https://github.com/LuauFlow/LuauFlowUEPlugin)** repository into `<YourUEProject>/Plugins/`, then run from the [`LuauFlow`](../../README.md) core repository:

```powershell
# 1. Build platform static libraries for Luau (with LUA_USE_LONGJMP=1 and exception-safe C bridge)
python Tools/BuildLuau.py --output "<YourUEProject>/Plugins/LuauFlowCore/Source/LuauThirdParty/Win64"

# 2. Sync Core sources & built-in scripts into LuauFlowCore (default: Windows Junction; add --bundle for standalone distribution)
python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore" --bundle
```

> Plugins exported with `--bundle` are fully self-contained and can be copied into any UE project without keeping the `LuauFlow` repository alongside them.

### Step 2: Copy & Enable Plugins

Copy the required plugin folders into `<YourUEProject>/Plugins/`:
- **Required**: [`LuauFlowCore`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore)
- **Host plugins (pick what you need)**: [`LuauFlowActor`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor) and/or [`LuauFlowMass`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass)
- **Optional extensions**: [`LuauFlowActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS), [`LuauFlowMassStandard`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard), [`LuauFlowMassActorBridge`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge)

Enable them in `<YourUEProject>.uproject` (example for an Actor-based project):

```json
{
  "Plugins": [
    { "Name": "LuauFlowCore", "Enabled": true },
    { "Name": "LuauFlowActor", "Enabled": true }
  ]
}
```

Add the modules to your game target's `*.Build.cs`:

```csharp
PublicDependencyModuleNames.AddRange(new string[] {
    "Core", "CoreUObject", "Engine", "AIModule",
    "LuauFlowRuntime", "LuauFlowActor"
});
```

### Step 3: Configure Project Settings

Open **Project Settings → Plugins → LuauFlow** (or edit `Config/DefaultLuauFlow.ini` for `ULuauFlowSettings`):
- **ExecutionPreset**: Select `UEDefaultReplication` for standard single-player or Dedicated/Listen Server games.
- **EntryModule**: Point to your entry Luau module (e.g., `Scripts/Game/Main.luau`).
- **Optional Protocols**: Enable `CoreRealtime` (`MoveTo`/`StopMove`) and/or `CorePresentation` (`PlayAction`/`SetSyncedState`) as needed.

---

## 4. Defining a Custom Buffer Protocol & Code Generation (Foundation)

> The packaged Unity host uses the built-in schemas. Generating a C# codec alone does not register a custom message with the native shared library. Use the built-in movement and signal messages for [07 · Unity Integration](./07-Unity-Integration.md).

In LuauFlow, all Host→Luau events (`dir: in`) and Luau→Host intents (`dir: out`) are defined once in [`*.buffer.yaml`](../../Protocols) and compiled into C++20, Luau, and optional C# (`.NET Standard 2.1`) codecs by [`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py). Authoring your project protocol is a foundational step for every integration.

### 4.1 Message ID Ranges

| Range | Allocation |
| --- | --- |
| `0x0000 .. 0x00FF` | Required [`Core`](../../Protocols/Core.buffer.yaml) orchestration & debug messages (`0x00F0..0x00FF` excluded from deterministic frame hashes) |
| `0x0100 .. 0x0FFF` | Built-in optional protocols: [`CorePresentation`](../../Protocols/CorePresentation.buffer.yaml), [`CoreRealtime`](../../Protocols/CoreRealtime.buffer.yaml), [`CoreDeterminism`](../../Protocols/CoreDeterminism.buffer.yaml) |
| `0x1000 .. 0x7FFF` | Official extension plugin protocols (e.g., [`ActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml)) |
| `0x8000 .. 0xFFFF` | **Reserved for project-specific custom protocols** |

### 4.2 Authoring a Project Protocol YAML

Create `Protocols/MyGame.buffer.yaml` in your project:

```yaml
schema: 1
module: MyGame
id_range: [0x8000, 0x80FF]
deterministic: false
imports: [Core]
targets: [cpp, luau] # Add csharp if C# wire codecs are needed

structs:
  TargetSnapshot:
    fields:
      - { name: Target, type: handle, required: true }
      - { name: ThreatScore, type: f32 }

messages:
  - name: AlertTriggered
    id: 0x8001
    dir: in
    fields:
      - { name: Snapshot, type: TargetSnapshot }
      - { name: Modifiers, type: "map<name, f32>", max_count: 16 }
  - name: CastSpell
    id: 0x8081
    dir: out
    async_token_field: Token
    fields:
      - { name: Token, type: u32 }
      - { name: SpellId, type: u32 }
      - name: CastTarget
        oneof:
          - { tag: 1, name: Entity, type: handle, required: true }
          - { tag: 2, name: GroundPos, type: vec3 }
      - { name: ExtraTags, type: "repeated<name>", max_count: 8 }
```

**Supported `schema: 1` type system** (fixed prefix + sequential bounded tail—no TLV/Varint):
- **Scalar & built-in types**: `bool`, `u8`/`u16`/`u32`/`u64`, `i8`/`i16`/`i32`/`i64`, `f32`/`f64`, `vec3`, `fixed` (8-byte little-endian `int64`, `SCALE = 10000`), `name` (32-bit interned `NameId`), and `handle` (64-bit entity handle; optional `required: true` enforces a live target).
- **Composite & bounded container types**: reusable `struct` definitions, tagged `oneof` unions (unused branch tail bytes are zero-padded and validated), bounded `repeated<T>` (`max_count`), and bounded `map<K, V>` (`max_count`, strictly ascending unique keys on the wire for O(log N) / deterministic validation).
- **Automatic validation & handle visiting**: Pure fixed-size messages keep `#pragma pack(1)` POD fast paths (`Msg.ReadPod(Payload)`). Messages containing `oneof` or variable tail containers automatically generate exception-free `ValidatePayload`, zero-allocation `View`/`Writer` types (`readonly ref struct` with zero `unsafe` in C#), and automatic `VisitHandles` (resolving only active `oneof` branches and containers with zero manual handle-offset registration).

### 4.3 Generating & Verifying Codecs

```powershell
# Generate codecs (MyGame.buffer.gen.hpp / MyGame.buffer.gen.luau, plus .gen.cs if targeted)
python LuauFlow/Tools/LuauFlowBufferGen.py --scan LuauFlow/Protocols --scan <YourProject>/Protocols

# CI consistency check (never hand-edit *.buffer.gen.* files)
python LuauFlow/Tools/LuauFlowBufferGen.py --scan LuauFlow/Protocols --scan <YourProject>/Protocols --check
```

- **UE Editor shortcut**: With `LuauFlowCore` enabled, you can also trigger protocol generation directly from the Editor menu.
- **Using generated codecs**:
  - **C++**: `#include "MyGame.buffer.gen.hpp"`, match `lf::gen::MyGame::MsgId::CastSpell` and read fixed PODs via `Msg.ReadPod(Payload)` or extended messages via the generated zero-copy `CastSpellView::TryRead(...)`, and register the protocol's `SchemaDesc` with `ULuauFlowSubsystem` before boot.
  - **Luau**: `local MyGame = require("@luauflow-gen/MyGame.buffer.gen")` and emit with `MyGame.write_CastSpell(Wire.out, ctx.id, ...)` (pre-validates inputs and reserves capacity atomically before writing).
- **Automatic `SchemaHash` guard**: At VM boot, every enabled module's 64-bit FNV-1a `SchemaHash` is verified. Any stale generated file immediately fails boot into `Faulted` rather than silently corrupting wire data.

---

## 5. Minimal Example: Guard Patrol AI

Below is a self-contained "Patrol → Chase on target spotted → Return on target lost" example with zero external demo dependencies.

### 5.1 Luau Script (`Scripts/Game/AI/Guard.luau`)

```lua
--!strict
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Actions = require("@luauflow/actions")
local Scheduler = require("@luauflow/scheduler")
local Core = require("@luauflow-gen/Core.buffer.gen")
local Realtime = require("@luauflow-gen/CoreRealtime.buffer.gen")

-- Intern names at load time to avoid hot-path allocations
local SCRIPT_GUARD = LF.name("AI.Guard")
local EVT_TARGET_SPOTTED = "TargetSpotted"
local EVT_TARGET_LOST = "TargetLost"

local PATROL_POINTS = {
    vector.create(0, 0, 0),
    vector.create(600, 0, 0),
    vector.create(600, 600, 0),
}

local GuardMachine = HFSM.define({
    name = "Guard",
    initial = "Patrol",
    blackboard = function()
        return {
            waypointIndex = 1,
            targetEntity = 0,
        }
    end,
    states = {
        Patrol = {
            on = {
                [EVT_TARGET_SPOTTED] = function(ctx, payload)
                    ctx.bb.targetEntity = payload.other or 0
                    return "Chase"
                end,
            },
            run = function(ctx)
                while true do
                    local idx = ctx.bb.waypointIndex :: number
                    local goal = PATROL_POINTS[idx]
                    local result = Actions.moveTo(ctx, goal, 60, Realtime.SpeedMode.Walk)
                    if result == Core.ActionResult.Succeeded then
                        Scheduler.wait(ctx, 1.5)
                        ctx.bb.waypointIndex = (idx % #PATROL_POINTS) + 1
                    else
                        Scheduler.wait(ctx, 0.5)
                    end
                end
            end,
        },
        Chase = {
            on = {
                [EVT_TARGET_LOST] = "Patrol",
            },
            run = function(ctx)
                local target = ctx.bb.targetEntity :: number
                if target == 0 then
                    return "Patrol"
                end
                Actions.moveToEntity(ctx, target, 120, Realtime.SpeedMode.Run)
                return "Patrol"
            end,
        },
    },
})

HFSM.register(SCRIPT_GUARD, GuardMachine)
return GuardMachine
```

Require it from your entry script `Scripts/Game/Main.luau`:

```lua
--!strict
require("./AI/Guard")
```

### 5.2 Minimal Actor Intent Executor (C++)

Implement `ILuauFlowActorIntentExecutor` in your game module to handle `MoveTo` and `StopMove` and report completion using the saved `FLuauFlowActionTicket`:

```cpp
#include "LuauFlowActorInterfaces.h"
#include "LuauFlowSubsystem.h"
#include "LuauFlowUEConvert.h"
#include "luauflow/generated/CoreRealtime.buffer.gen.hpp"
#include "AIController.h"

class FSimpleGuardExecutor final : public ILuauFlowActorIntentExecutor
{
public:
    virtual bool SupportsIntent(uint16 MessageId) const override
    {
        using namespace lf::gen::CoreRealtime;
        return MessageId == MsgId::MoveTo
            || MessageId == MsgId::MoveToEntity
            || MessageId == MsgId::StopMove;
    }

    virtual bool ExecuteIntent(FLuauFlowHandle LogicalHandle, ULuauFlowComponent* OptionalComponent,
        const lf::MessageView& Msg, const FLuauFlowActionTicket* OptionalTicket) override
    {
        using namespace lf::gen::CoreRealtime;
        AActor* Owner = OptionalComponent ? OptionalComponent->GetOwner() : nullptr;
        APawn* Pawn = Cast<APawn>(Owner);
        AAIController* AIC = Pawn ? Cast<AAIController>(Pawn->GetController()) : nullptr;
        if (!AIC) return false;

        if (Msg.MsgId == MsgId::MoveTo)
        {
            MoveTo Payload{};
            if (!Msg.ReadPod(Payload) || !OptionalTicket) return false;

            ActiveTicket = *OptionalTicket;
            const FVector Goal = LuauFlowUE::ToFVector(Payload.Goal);
            // Start UE pathfinding and call SubmitActionDone(ActiveTicket, ...) in OnMoveCompleted
            AIC->MoveToLocation(Goal, Payload.AcceptRadius);
            return true;
        }
        if (Msg.MsgId == MsgId::StopMove)
        {
            AIC->StopMovement();
            if (ActiveTicket.IsSet())
            {
                if (ULuauFlowSubsystem* Sub = Owner->GetWorld()->GetSubsystem<ULuauFlowSubsystem>())
                {
                    Sub->SubmitActionDone(*ActiveTicket, static_cast<uint8>(lf::gen::Core::ActionResult::Cancelled));
                }
                ActiveTicket.Reset();
            }
            return true;
        }
        return false;
    }

    virtual void CancelAction(FLuauFlowHandle, ULuauFlowComponent* OptionalComponent, uint32 Token) override
    {
        if (ActiveTicket.IsSet() && ActiveTicket->GetToken() == Token)
        {
            if (AActor* Owner = OptionalComponent ? OptionalComponent->GetOwner() : nullptr)
            {
                if (APawn* Pawn = Cast<APawn>(Owner))
                {
                    if (AAIController* AIC = Cast<AAIController>(Pawn->GetController()))
                    {
                        AIC->StopMovement();
                    }
                }
            }
            ActiveTicket.Reset();
        }
    }

    virtual void OnEntityUnbinding(FLuauFlowHandle, ULuauFlowComponent*) override { ActiveTicket.Reset(); }
    virtual void HandleRequestDespawn(FLuauFlowHandle, ULuauFlowComponent* Comp, uint8) override
    {
        if (Comp && Comp->GetOwner()) Comp->GetOwner()->Destroy();
    }

private:
    TOptional<FLuauFlowActionTicket> ActiveTicket;
};
```

### 5.3 Bind to an Actor & Run

1. Register your executor factory with `ULuauFlowActorSubsystem::RegisterExecutorFactory` during game/world initialization.
2. Add a `ULuauFlowComponent` to your Guard Character and set `ScriptName` to `"AI.Guard"`.
3. Press **Play in Editor (PIE)**. Send `"TargetSpotted"` via `ULuauFlowActorSubsystem::SendEvent` to transition into `Chase`.

*(Note: For Mass ECS, GAS, or custom protocols, see [05 · Unreal Engine Integration](./05-UE-Integration.md) and [06 · Advanced Topics](./06-Advanced-Topics.md).)*

---

Previous: [02 · Architecture](./02-Architecture.md) | Next: [04 · Luau Scripting](./04-Luau-Scripting.md)

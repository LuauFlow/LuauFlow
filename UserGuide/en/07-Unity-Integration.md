# 07 · Unity integration

**English** · [简体中文](../zh-CN/07-Unity-Integration.md) · [Contents](../README.md)

The [Unity SDK v0.2.0](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) ships as three UPM packages. For a quick installation check, use the [Object configuration](#object) and [move a cube in section 3](#3-move-one-cube-two-metres). You supply one Luau entry module and one executor.

## 1. Requirements and installation

| Use | Version and scope |
| --- | --- |
| Primary | Unity 6000.3.18f1 on Win64. Object uses Mono and IL2CPP High, mixed hosts use IL2CPP High |
| Compatibility | Core and Object on 2022.3.14f1 with Mono and IL2CPP High |
| ECS | Unity Entities 1.3.14 declares 2022.3.20f1 as its minimum. The ECS checks run on the primary Editor above |
| Libraries | C# 9, .NET Standard 2.1, native ABI 1. Linux x64 coverage includes the shared library and managed loading. Mobile, macOS and WebGL binaries are unavailable |

Install Git on the PATH inherited by Unity. Choose one configuration and merge the entries into the existing `dependencies` in `Packages/manifest.json`. Include Core explicitly in every configuration. Pin all Git URLs to the same tag. Preserve other project dependencies and let Package Manager finish resolving them.

**Verify the installation.** The [SDK README](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) and both ECS profiles below pin `com.unity.entities` to 1.3.14. If your project already uses a compatible version, you can keep it. Check that Package Manager shows `0.2.0` for each LuauFlow package. In `Packages/packages-lock.json`, each LuauFlow entry should have `source` set to `git` and the same `hash` as [release commit `d2d7259`](https://github.com/LuauFlow/LuauFlowUnity/commit/d2d725916be9924261b5ba818e329ca74a447420). Commit the project manifest and lock file together.

### Core

```json
{
  "dependencies": {
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0"
  }
}
```

### Object

```json
{
  "dependencies": {
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0",
    "com.luauflow.object": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.object#v0.2.0"
  }
}
```

### Entities

```json
{
  "dependencies": {
    "com.unity.entities": "1.3.14",
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0",
    "com.luauflow.entities": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.entities#v0.2.0"
  }
}
```

### Mixed

```json
{
  "dependencies": {
    "com.unity.entities": "1.3.14",
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0",
    "com.luauflow.object": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.object#v0.2.0",
    "com.luauflow.entities": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.entities#v0.2.0"
  }
}
```

## 2. Script roots and the frame clock

| Module | Editor | Desktop Player |
| --- | --- | --- |
| `@game/main` | Project file `Assets/StreamingAssets/LuauFlow/Scripts/Game/main.luau` | `StreamingAssets/LuauFlow/Scripts/Game/main.luau` |
| `@luauflow` | Core package [`Scripts~/LuauFlow`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/LuauFlow) | `StreamingAssets/LuauFlow/PackageScripts/LuauFlow` |
| `@luauflow-gen` | Core package [`Scripts~/Generated`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/Generated) | `StreamingAssets/LuauFlow/PackageScripts/Generated` |

`LuauFlowWorld.CreateScriptSource()` uses Package Manager to locate the installed package. The Player build includes the built-in scripts automatically. Save game modules as UTF-8. Use forward slashes and omit the extension in require calls. `DirectoryScriptSource` still supports legacy projects with sibling Game, LuauFlow and Generated folders. For custom storage, implement `ILuauFlowScriptSource.TryRead` and return UTF-8 bytes for each requested virtual path.

`LuauFlowWorld.Start` creates the session, checks the ABI, freezes enabled schemas and checks the combined SchemaHash. It then invokes the configuration callback before Boot. Core messages are always present. `LfSchemas.Realtime` enables movement in this example. Combine flags with bitwise OR to add `Presentation`. The current managed host supports the built-in schemas.

`v0.2.0` supports multiple independent runtimes in one Unity session. Existing calls to `LuauFlowWorld.Start` and `Current` use key 0. Each runtime has one driver. Object and ECS share its clock when they belong to the same runtime. See [chapter 08](08-Runtime-Isolation-and-Extensibility.md) for creation, policies and teardown. The default Object clock is `EnginePlayerLoop`. ECS and mixed projects use `EcsSystemGroup`. Lockstep uses `ExternalLogicFrame`. The latter two claim the driver during configuration. Keep all VM calls on the Unity main thread that created the Runtime.

## 3. Move one cube two metres

Create a Cube at the origin in an empty scene. Use the default project assembly or reference `LuauFlow.Unity.Core` and `LuauFlow.Unity.Object` from your asmdef and keep the precompiled DLL references. Start with the `main.luau` path from [section 2](#2-script-roots-and-the-frame-clock).

```luau
local boot = require("@luauflow/boot")
local LF = require("@luauflow/core")
local HFSM = require("@luauflow/hfsm")
local Scheduler = require("@luauflow/scheduler")
local Wire = require("@luauflow/wire")
local Core = require("@luauflow-gen/Core.buffer.gen")
local RT = require("@luauflow-gen/CoreRealtime.buffer.gen")

local function move(ctx, token)
    return RT.write_MoveTo(Wire.out, ctx.id, token, vector.create(2, 0, 0), 0.05, 1)
end

local function run(ctx)
    local result = Scheduler.runAction(ctx, move, nil)
    assert(result == Core.ActionResult.Succeeded)
end

HFSM.register(LF.name("Agent"), HFSM.define({
    name = "Agent", initial = "Go", stateNames = { "Go" },
    states = { Go = { run = run } },
}))
return boot
```

Save the following as `Assets/MoveAgent.cs` and attach it to the Cube. `RequireComponent` adds `LuauFlowAgent`. Keep the default `Script Name = Agent` and automatic registration.

```csharp
using System.Collections.Generic;
using LuauFlow.Object;
using LuauFlow.Protocol.Core;
using LuauFlow.Protocol.CoreRealtime;
using LuauFlow.Runtime;
using LuauFlow.Unity.Core;
using LuauFlow.Unity.Object;
using UnityEngine;

[RequireComponent(typeof(LuauFlowAgent))]
public sealed class MoveAgent : MonoBehaviour, ILuauFlowIntentExecutor
{
    private LuauFlowRuntime world;
    private LuauFlowActionTicket pending;
    private Vector3 goal;

    void Start()
    {
        var options = new LuauFlowOptions(LuauFlowWorld.CreateScriptSource(), "@game/main")
        {
            Schemas = LfSchemas.Realtime,
            Log = LuauFlowWorld.Log
        };
        world = LuauFlowWorld.Start(options, LuauFlowAgent.Configure);
    }

    public void GetSupportedIntents(List<ushort> ids) => ids.Add(MoveTo.MessageId);

    public bool Execute(ulong handle, ILuauFlowObjectBinding binding, in LfMessageView msg,
        in LuauFlowActionTicket ticket, bool hasTicket)
    {
        if (!hasTicket || pending.IsValid || ticket.Handle != handle ||
            msg.MessageId != MoveTo.MessageId || !MoveTo.TryRead(msg.Payload, out var move))
            return false;
        goal = new Vector3(move.Goal.X, move.Goal.Y, move.Goal.Z);
        pending = ticket;
        return true;
    }

    void FixedUpdate()
    {
        if (!pending.IsValid) return;
        transform.position = Vector3.MoveTowards(transform.position, goal, 2f * Time.fixedDeltaTime);
        if (transform.position != goal) return;
        var ticket = pending;
        pending = default;
        LuauFlowAgent.Complete(ticket, ActionResult.Succeeded);
        Debug.Log("LF_AGENT_DONE");
    }

    public void CancelAction(ulong h, ILuauFlowObjectBinding b, uint token)
    {
        if (pending.Handle == h && pending.Token == token) pending = default;
    }

    public void OnEntityUnbinding(ulong h, ILuauFlowObjectBinding b) => pending = default;

    public void HandleRequestDespawn(ulong h, ILuauFlowObjectBinding b, byte reason) =>
        gameObject.SetActive(false);

    void OnDestroy()
    {
        if (world != null && LuauFlowWorld.Current == world) LuauFlowWorld.Shutdown();
    }
}
```

Enter Play Mode. The cube moves from X = 0 to X = 2 and logs `LF_AGENT_DONE` once after about a second. A Luau assertion checks the result on the next step. This example combines bootstrap and execution for one cube. For multiple agents, move startup and shutdown into one scene-level component and keep the executor and Agent on each character.

## 4. Intents, cancellation and receipts

- Attach executors before binding. Two executors on one object cannot claim the same message ID. Routing first selects the entity and then the message ID.
- `LfMessageView` and its payload expire when the callback returns. Copy the goal and the immutable ticket containing RuntimeId, full Handle, Token and StartEpoch. Return `false` to reject an action and let the host handle failure. Report one terminal result for each accepted host action.
- On a state exit, `CancelAction` routes the token to the original executor and revokes completion rights. Cancel only the matching work and leave a replacement issued in the same step intact. If your project handles `StopMove`, send one `Cancelled` for a still-active move.
- Both control messages and simulation-owned asynchronous intents can arrive without a host ticket. Check `msg.HasAsyncToken`, `hasTicket` and completion authority. Leave simulation receipts to the owner. Stop tasks and remove delegates on unbind. The project decides whether a `RequestDespawn` leads to pooling or destruction.

## 5. ECS and mixed hosts

Use the Entities configuration and the same `main.luau`. Attach `StartAgents.cs` to an empty GameObject in a fresh scene. With a custom asmdef, reference `LuauFlow.Unity.Entities`, Core, Unity.Entities and the Collections and Burst assemblies you use. Alternatively, bake `LuauFlowAuthoring` in a SubScene in place of the manual spawn. For baked entities omit both the creation and cleanup of agent and let the SubScene own their lifetime.

```csharp
using LuauFlow.Protocol.CoreRealtime;
using LuauFlow.Runtime;
using LuauFlow.Unity.Core;
using LuauFlow.Unity.Entities;
using Unity.Collections;
using Unity.Entities;
using UnityEngine;

public sealed class StartAgents : MonoBehaviour
{
    private LuauFlowRuntime runtime;
    private World world;
    private Entity agent;

    void Start()
    {
        world = World.DefaultGameObjectInjectionWorld;
        var manager = world.EntityManager;
        var options = new LuauFlowOptions(LuauFlowWorld.CreateScriptSource(), "@game/main")
        {
            Driver = LuauFlowStepDriverMode.EcsSystemGroup
        };
        runtime = LuauFlowWorld.Start(options, rt =>
        {
            new LuauFlowEcsWorld(rt, manager, new[] { MoveTo.MessageId });
        });
        agent = manager.CreateEntity();
        manager.AddComponentData(agent, new LuauFlowPendingSpawn
        {
            ScriptName = new FixedString128Bytes("Agent")
        });
    }

    void OnDestroy()
    {
        if (world != null && world.IsCreated && agent != Entity.Null)
        {
            var manager = world.EntityManager;
            var host = LuauFlowEcsWorld.Active;
            if (host != null && host.Manager.Equals(manager)) host.Complete();
            if (manager.Exists(agent)) manager.DestroyEntity(agent);
        }
        if (runtime != null && LuauFlowWorld.Current == runtime) LuauFlowWorld.Shutdown();
    }
}
```

Add `AckSystem.cs`. This minimal test acknowledges a command immediately to exercise the batch and receipt path. Real executors should wait for the project action to finish. On the next fixed step, `LuauFlowEcsWorld.Active.Accepted` should reach 1.

```csharp
using LuauFlow.ECS;
using LuauFlow.Protocol.Core;
using LuauFlow.Unity.Entities;
using Unity.Burst;
using Unity.Collections;
using Unity.Entities;
using Unity.Jobs;

[BurstCompile]
public struct AckJob : IJob
{
    [ReadOnly] public NativeArray<IntentCommand> Input;
    public NativeQueue<EcsReceiptCandidate>.ParallelWriter Output;

    public void Execute()
    {
        foreach (var cmd in Input)
            if (cmd.Ticket.Token != 0)
                Output.Enqueue(new EcsReceiptCandidate(cmd.Key, cmd.Ticket, ActionResult.Succeeded));
    }
}

[UpdateInGroup(typeof(FixedStepSimulationSystemGroup))]
[UpdateAfter(typeof(LuauFlowStepSystem))]
public partial class AckSystem : SystemBase
{
    protected override void OnUpdate()
    {
        var host = LuauFlowEcsWorld.Active;
        if (host == null || !host.Manager.Equals(EntityManager)) return;
        Dependency = new AckJob {
            Input = host.Commands.AsArray(),
            Output = host.Receipts.AsParallelWriter()
        }.Schedule(Dependency);
        host.Register(Dependency);
    }
}
```

Each fixed step completes registered jobs, cleans up dead entities, spawns new entities, drains receipts and runs one Step. Project systems then consume `Commands` and `Payloads`. Preserve Sequence order within each entity and copy any data needed beyond the step. Workers use only POD data and Native containers. Candidates retain Index, Version and the original ticket. The main thread checks both identity and ticket before submission and drops stale candidates.

For mixed hosts keep this bootstrap. Call `LuauFlow.Unity.Object.LuauFlowAgent.Configure(rt)` in the same callback that creates the ECS world. Remove startup and shutdown from the individual Object executors. Both host types share a clock. Cross-host migration is outside this release. The shared clock drives Luau. MonoBehaviour.FixedUpdate and the Entities fixed-step group may run at different rates. For movement synchronized with each step, advance the Object movement from a project system in that group using its delta time.

## 6. Queries, hot reload and statistics

Place this registration in the Start configuration callback, with `rt` as its argument. Update the visible dictionary between steps and treat it as read-only during queries. A valid entity without a snapshot returns Nil. The native layer rejects a zero or stale ID before entering the callback.

```csharp
var visible = new System.Collections.Generic.Dictionary<ulong, bool>();
rt.RegisterQuery("isVisible", new[] { LfQueryKind.EntityId }, LfQueryKind.Bool,
    args => visible.TryGetValue(args[0].EntityId, out var seen)
        ? new LfQueryValue { Kind = LfQueryKind.Bool, Boolean = (byte)(seen ? 1 : 0) }
        : default, nullable: true);
```

Call `LF.query.isVisible(ctx.id)` from Luau. Avoid stepping, mutating or destroying the Runtime from a reverse callback. In a nondeterministic Editor session the default source watches an existing Game folder. To reload manually, call `runtime.HotReload("@game/AI/Guard")` on the main thread between steps. Inspect `Status` and `Diagnostic`. Regenerate and restart for schema changes.

Call `runtime.TryGetStats(out var stats)` from `AfterStep` or between steps. An older library without the entry point or an invalid read window returns false. `NativeStepNanoseconds` measures the last closed step and excludes managed dispatch. Subtract consecutive readings for the cumulative `GCNanoseconds` and `AllocatedBytes` counters. `VMBytes` and `PeakVMBytes` are current and peak gauges. `LastManagedStepTicks` includes `LastDispatchTicks`. Multiply by `1000.0 / System.Diagnostics.Stopwatch.Frequency` for milliseconds and avoid double counting.

## 7. Deterministic simulation

In a separate startup flow use [lockstep.luau](../../tests/fixtures/host/lockstep.luau) as `Game/lockstep.luau`. Use the imports from [section 3](#3-move-one-cube-two-metres) and run this code in a startup method. These entities have no visual shells. The native simulation owns completion.

```csharp
var options = LuauFlowOptions.CoreDeterministic(
    LuauFlowWorld.CreateScriptSource(), "@game/lockstep", 777);
options.FixedDtMs = 20;
options.Actions.Add(("Wave", 7, 60));
System.Func<uint, double, LfStepStatus> step = null;
var runtime = LuauFlowWorld.Start(options, rt => {
    step = LuauFlowWorld.ClaimDriver(rt);
    LuauFlowAgent.Configure(rt);
});
var visual = new List<ILuauFlowIntentExecutor>();
var a = LuauFlowAgent.Host.SpawnLogical("Agent", 1, 123, visual);
var b = LuauFlowAgent.Host.SpawnLogical("Agent", 0, 456, visual);
if (!runtime.SetPositionFixed(a, -4000, 2000, 500) ||
    !runtime.SetPositionFixed(b, 100, 200, 300) ||
    step(1, 0.020) != LfStepStatus.Ok ||
    !runtime.GetFrameHash(1, out var hash) ||
    !runtime.GetPositionFixed(b, out var x, out var y, out var z))
    throw new System.InvalidOperationException("Lockstep failed", runtime.LastError);
```

Continue with increasing frame numbers and a fixed 20 ms step from your external clock. Call `LuauFlowWorld.Shutdown()` at the end. Match schemas, name interning order, MatchSeed, per-entity spawn seeds, action names, 8-bit IDs and integer DurationMs across peers. Compare `runtime.ActionCatalogHash`. Coordinates are signed fixed-point raw values scaled by 10000. Supply a producer and monotonically increasing sequence for external input. See [Lockstep.cs](../../csharp/LuauFlow.Validation/Lockstep.cs) for a 10,000-frame comparison of Outbound bytes, hashes, positions and terminal results.

## 8. Building and troubleshooting

- **Missing modules in a Player.** Check the package script source, file name case, `StreamingAssets/LuauFlow/PackageScripts` and the Game folder. Core uses `BuildPlayerProcessor` to include scripts and `IUnityLinkerProcessor` to supply [`Linker~/link.xml`](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Linker~/link.xml). Mono and IL2CPP High share the same script layout. The package handles SDK scripts and stripping rules without creating files in Assets.
- **Native library missing or ABI mismatch.** Check x86_64 import settings for `luauflow.dll` on Win64 or `libluauflow.so` on Linux. Confirm ownership and back up conflicting copies before removing them. Close Editors that hold native library locks before upgrading.
- **No actions.** Check the Agent script name, executor capabilities, Runtime.State and LastError. If you see `World already started`, check for duplicate default bootstraps or reused `RuntimeKey` values. Remove any embedded copy of the same Git package after preserving local changes.
- **Upgrade from 0.1.x.** Change the Git URL suffix for every installed LuauFlow package to `#v0.2.0` in `Packages/manifest.json`. Preserve unrelated dependencies. After Unity resolves the packages, check the versions and commit as described in section 1. Existing default-world bootstraps still work.
- **Uninstall.** Call `LuauFlowWorld.ShutdownAll()`, remove project code and asmdef references to the adapters, then remove optional hosts before Core. Keep your own Game scripts.

## 9. Building from source and validating

Git UPM users can skip compilation. For local builds use sibling checkouts at [`LuauFlow/`](https://github.com/LuauFlow/LuauFlow) and [`LuauFlowWorkspace/LuauFlowUnity/`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0). Install CMake 3.28+, a C++20 toolchain, Python, .NET 10 SDK and the .NET 8 runtime. On Windows use an x64 VS developer shell with an MSVC ABI toolchain. Run these commands from the workspace root.

```sh
git clone https://github.com/LuauFlow/LuauFlow.git LuauFlow
git clone --branch v0.2.0 https://github.com/LuauFlow/LuauFlowUnity.git LuauFlowWorkspace/LuauFlowUnity
python LuauFlow/Tools/RunHostTests.py
python LuauFlow/Tools/SyncToUnity.py --copy --clean --target MyUnityProject
```

In a fresh target project, `--source` replaces the managed DLLs with sources. `--without-entities` selects Core and Object only. `--bundle` requires both native libraries and adds the generator and Core YAML files. SDK maintainers can use `--refresh-sdk` to refresh dependencies matching the exact Git baseline in the Unity checkout. Normal sync protects unowned files and local edits.

For Win64, first generate the local reference data with the [host tests](../../Tools/RunHostTests.py) above. Run `python LuauFlow/Tools/RunUnityValidation.py --editor "<Unity.exe>" --version 6000.3.18f1 --git-ref v0.2.0`. Object builds both backends by default. Add `--mixed` for the IL2CPP mixed-host check. The tool reads isolated [Object inputs](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.object/Tests~) and [ECS inputs](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities/Tests~) from the same commit. Logs and verification projects stay in the local build directory.

[Previous · Advanced topics](06-Advanced-Topics.md) · [Contents](../README.md) · [Next · Runtime isolation and extensibility](08-Runtime-Isolation-and-Extensibility.md)

# 06 · Unity Integration

**English** · [简体中文](../zh-CN/06-Unity-Integration.md) · [Contents](../README.md)

To try [Unity SDK v0.2.0](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0), [install Core and Object](#object-install) and [move a cube two metres](#object). For Entities, reuse the Luau script from the cube example with the [ECS bootstrap and receipt system](#ecs).

[1 Versions](#versions) · [2 Install](#install) · [3 World](#world) · [4 Object](#object)

[5 Receipts](#receipts) · [6 Entities](#ecs) · [7 Mixed](#mixed-hosts) · [8 Instances](#instances)

[9 Simulation](#simulation) · [10 Tools](#tools) · [11 Player](#player) · [12 Validation](#validation)

[13 Help](#troubleshooting)

<a name="versions"></a>

## 6.1 Requirements and compatibility

| Use | Version and scope |
| --- | --- |
| Primary | Unity 6000.3.18f1 on Win64. Object uses Mono and IL2CPP High, mixed hosts use IL2CPP High |
| Compatibility | Core and Object on 2022.3.14f1 with Mono and IL2CPP High |
| ECS | Unity Entities 1.3.14 declares 2022.3.20f1 as its minimum. The ECS checks run on the primary Editor above |
| Libraries | C# 9, .NET Standard 2.1, native ABI 1. Linux x64 coverage includes the shared library and managed loading. |

<a name="install"></a>

## 6.2 Four Git UPM installation profiles

Install Git on the PATH inherited by Unity. Choose one configuration and merge the entries into the existing `dependencies` in `Packages/manifest.json`. Include Core explicitly in every configuration. Pin all Git URLs to the same tag. Preserve other project dependencies and let Package Manager finish resolving them.

**Verify the installation.** The [SDK README](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) and both ECS profiles below pin `com.unity.entities` to 1.3.14. If your project already uses a compatible version, you can keep it. Check that Package Manager shows `0.2.0` for each LuauFlow package. In `Packages/packages-lock.json`, each LuauFlow entry should have `source` set to `git` and the same `hash` as [release commit `d2d7259`](https://github.com/LuauFlow/LuauFlowUnity/commit/d2d725916be9924261b5ba818e329ca74a447420). Commit the project manifest and lock file together.

[Core only](#core) · [GameObject](#object-install) · [ECS alone](#entities) · [Mixed hosts](#mixed)

### Core

```json
{
  "dependencies": {
    "com.luauflow.core": "https://github.com/LuauFlow/LuauFlowUnity.git?path=/Packages/com.luauflow.core#v0.2.0"
  }
}
```

<a name="object-install"></a>

### Core + Object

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

<a name="world"></a>

## 6.3 World settings, script roots and clocks

| Module | Editor | Desktop Player |
| --- | --- | --- |
| `@game/main` | Project file `Assets/StreamingAssets/LuauFlow/Scripts/Game/main.luau` | `StreamingAssets/LuauFlow/Scripts/Game/main.luau` |
| `@luauflow` | Core package [`Scripts~/LuauFlow`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/LuauFlow) | `StreamingAssets/LuauFlow/PackageScripts/LuauFlow` |
| `@luauflow-gen` | Core package [`Scripts~/Generated`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core/Scripts~/Generated) | `StreamingAssets/LuauFlow/PackageScripts/Generated` |

`LuauFlowWorld.CreateScriptSource()` uses Package Manager to locate the installed package. The Player build includes the built-in scripts automatically. Save game modules as UTF-8. Use forward slashes and omit the extension in require calls. `DirectoryScriptSource` still supports legacy projects with sibling Game, LuauFlow and Generated folders. For custom storage, implement `ILuauFlowScriptSource.TryRead` and return UTF-8 bytes for each requested virtual path.

`LuauFlowWorld.Start` creates the session, checks the ABI, freezes enabled schemas and checks the combined SchemaHash. It then invokes the configuration callback before Boot. Core messages are always present. `LfSchemas.Realtime` enables movement in this example. Combine flags with bitwise OR to add `Presentation`. The current managed host supports the built-in schemas.

`LuauFlowWorld.Start` and `Current` use key 0. Each runtime has one driver. Object uses `EnginePlayerLoop`. For ECS or mixed hosts, construct `LuauFlowEcsWorld` in the configuration callback to claim `EcsSystemGroup`. For `ExternalLogicFrame` call `ClaimDriver` during configuration. Run all VM calls on the Unity main thread that created the runtime. [Create another instance](#instances) for a separate clock or script root.

Alternatively, in the Project window choose **Create → LuauFlow → World settings** to create a [LuauFlowSettings](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Runtime/LuauFlowSettings.cs) asset. Set Entry Module, Schemas and Driver, then assign it to a serialized `settings` field on the bootstrap component. Replace the options constructor below with `var options = settings.Options();`. The bootstrap still calls `Start` once.

<a name="object"></a>

## 6.4 Object example · move a cube two metres

Create a Cube at the origin in an empty scene. Use the default project assembly or reference `LuauFlow.Unity.Core` and `LuauFlow.Unity.Object` from your asmdef and keep the precompiled DLL references. Start with the `main.luau` path from [the script root table](#world).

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

<a name="receipts"></a>

## 6.5 Execution, cancellation and receipts

- Attach executors before binding. Two executors on one object cannot claim the same message ID. Routing first selects the entity and then the message ID.
- `LfMessageView` and its payload expire when the callback returns. Copy the goal and the immutable ticket containing RuntimeId, full Handle, Token and StartEpoch. Return `false` to reject an action and let the host handle failure. Report one terminal result for each accepted host action.
- On a state exit, `CancelAction` routes the token to the original executor and revokes completion rights. Cancel only the matching work and leave a replacement issued in the same step intact. If your project handles `StopMove`, send one `Cancelled` for a still-active move.
- Both control messages and simulation-owned asynchronous intents can arrive without a host ticket. Check `msg.HasAsyncToken`, `hasTicket` and completion authority. Leave simulation receipts to the owner. Stop tasks and remove delegates on unbind. The project decides whether a `RequestDespawn` leads to pooling or destruction.

<a name="ecs"></a>

## 6.6 Entities, authoring and Burst jobs

Use the [Entities profile](#entities) and only the `main.luau` script from the [cube example](#object). In a fresh scene attach `StartAgents.cs` to an empty GameObject. For a custom asmdef reference `LuauFlow.Unity.Entities`, `LuauFlow.Unity.Core`, `Unity.Entities`, `Unity.Collections` and `Unity.Burst`. Alternatively, bake `LuauFlowAuthoring` in a SubScene with Script Name, Runtime Key and Spawn Flags. When baking, omit manual creation and destruction of `agent` and let the SubScene own its lifetime.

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

<a name="mixed-hosts"></a>

## 6.7 Share a clock between Object and ECS

Use the [mixed profile](#mixed) with `StartAgents` as the sole bootstrap. Keep the `MoveAgent` executor but remove its world startup and shutdown logic. Replace the `LuauFlowWorld.Start` call in `StartAgents.Start` with this fragment.

```csharp
runtime = LuauFlowWorld.Start(options, rt =>
{
    LuauFlow.Unity.Object.LuauFlowAgent.Configure(rt);
    new LuauFlowEcsWorld(rt, manager, new[] { MoveTo.MessageId });
});
```

Both hosts use one `EcsSystemGroup` clock. Do not step Object again. `MonoBehaviour.FixedUpdate` and the Entities fixed-step group may run at different rates. To align movement with each step, update Objects in a project system in that group using its delta time.

<a name="instances"></a>

## 6.8 Create, bind and dispose multiple runtimes

Start the default world as in the [Object example](#object). This helper uses Core and Object. Call `var context = Simulations.StartSecond(LuauFlowWorld.ScriptRoot);` to start a second world or pass a different root containing `Game/main.luau`. Each instance loads its own copy of modules with the same name.

```csharp
using LuauFlow.Runtime;
using LuauFlow.Unity.Core;
using LuauFlow.Unity.Object;

public static class Simulations
{
    public static LuauFlowWorldContext StartSecond(string scriptsRoot)
    {
        var options = new LuauFlowOptions(
            LuauFlowWorld.CreateScriptSource(scriptsRoot), "@game/main")
        {
            Policy = new LfRuntimePolicy
            {
                Modules = new[] { "@game/", "@luauflow/", "@luauflow-gen/" },
                Load = LfScriptLoadPolicy.SourceOnly,
                Limits = new LfRuntimeLimits
                {
                    MaxEntities = 256,
                    MaxModuleBytes = 1024 * 1024,
                    MaxRequireDepth = 32
                }
            }
        };
        return LuauFlowWorld.Create(7, options, LuauFlowAgent.Configure);
    }
}
```

Set `LuauFlowAgent.RuntimeKey` to 7 before enabling the second group of GameObjects. `LuauFlowWorld.Current`, `LuauFlowAgent.Host` and `LuauFlowEcsWorld.Active` always refer to key 0. Use `LuauFlowWorld.Get(7)`, `LuauFlowAgent.GetHost(7)` or `LuauFlowEcsWorld.Find(manager, 7)` for the other room. Subscribe to `BeforeStep`, `AfterStep` and `Current.OnRuntimeUnavailable` on the returned context. A custom VFS can request hot reload on the owner thread.

Object-only rooms use `EnginePlayerLoop`. For a mixed room, select `EcsSystemGroup` and call `LuauFlowAgent.Configure(runtime)` and construct a `LuauFlowEcsWorld` in the same configuration callback. Set the same key on authoring data. Each room owns commands, payloads, receipts and job dependencies. Complete previous jobs before cleanup, spawn, receipt drain, step and dispatch. Workers only submit receipt candidates. An external clock must call `LuauFlowWorld.ClaimDriver(runtime)` once during configuration.

`context.Reboot()` preserves the managed driver credential and invalidates old entities and tickets. `LuauFlowWorld.Destroy(7)` releases just that room. `Shutdown()` targets key 0. Use `ShutdownAll()` at the end of the session.

Disable and unbind a GameObject before changing its runtime key. Static `LuauFlowWorld.AfterStep` covers only key 0. Subscribe to each `context.AfterStep` for multiple worlds. See [access rules and limits](07-Advanced-Topics.md#modules).

<a name="simulation"></a>

## 6.9 Synchronous queries and deterministic simulation

### Synchronous queries

Place this registration in the Start configuration callback, with `rt` as its argument. Update the visible dictionary between steps and treat it as read-only during queries. A valid entity without a snapshot returns Nil. The native layer rejects a zero or stale ID before entering the callback.

```csharp
var visible = new System.Collections.Generic.Dictionary<ulong, bool>();
rt.RegisterQuery("isVisible", new[] { LfQueryKind.EntityId }, LfQueryKind.Bool,
    args => visible.TryGetValue(args[0].EntityId, out var seen)
        ? new LfQueryValue { Kind = LfQueryKind.Bool, Boolean = (byte)(seen ? 1 : 0) }
        : default, nullable: true);
```

Call `LF.query.isVisible(ctx.id)` in Luau. The callback reads a prepared snapshot. Do not advance, mutate or destroy the runtime from a query.

### External clock and fixed-point movement

In a separate startup flow use [lockstep.luau](../../tests/fixtures/host/lockstep.luau) as `Game/lockstep.luau`. Use the imports from [the Object example](#object) and run this code in a startup method. These entities have no visual shells. The native simulation owns completion.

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

Also match the combined SchemaHash and PolicyHash across peers. See [determinism and replay](07-Advanced-Topics.md#determinism).

<a name="tools"></a>

## 6.10 Unity development tools

### Update scripts in Play Mode

1. With [UnityScriptSource](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Runtime/UnityScriptSource.cs), create `Scripts/Game` before starting. Package Manager locates the bundled modules. In the Editor each non-deterministic instance watches its Game directory recursively. `DirectoryScriptSource` watches its own root.
2. Save a loaded `.luau` module. File creation, writes and renames enter a queue. The [world](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Runtime/LuauFlowWorld.cs) processes current-generation changes before the next Step. On failure, read the Console diagnostic, correct the source and save again. Regenerate and restart after protocol layout changes.
3. With a custom source, reload manually on the main thread between steps. This fragment uses the cube imports and assumes runtime 7 has already loaded `Game/AI/Guard.luau`.

```csharp
var rt = LuauFlowWorld.Get(7)?.Current;
if (rt != null)
{
    var result = rt.HotReload("@game/AI/Guard");
    if (result.Status != 0) Debug.LogWarning(result.Diagnostic);
    else Debug.Log($"Reloaded {result.Count}, migrated {result.MigratedEntities}");
}
```

A `result.Status` of `0` means success, `1` failure, `2` invalid state, `3` disabled under deterministic execution and `4` restart required. Read `Diagnostic` on a nonzero status and avoid retrying during dispatch.

### Inspect one runtime

Call `runtime.TryGetStats(out var stats)` from `AfterStep` or between steps. An older library without the entry point or an invalid read window returns false. `NativeStepNanoseconds` measures the last closed step and excludes managed dispatch. Subtract consecutive readings for the cumulative `GCNanoseconds` and `AllocatedBytes` counters. `VMBytes` and `PeakVMBytes` are current and peak gauges. `LastManagedStepTicks` includes `LastDispatchTicks`. Multiply by `1000.0 / System.Diagnostics.Stopwatch.Frequency` for milliseconds and avoid double counting.

Use `LuauFlowWorld.Get(key)?.Current` to identify the runtime. Add this on-demand diagnostic method to a bootstrap component. Read the fault snapshot before deciding whether to restart.

```csharp
static void InspectWorld(uint key)
{
    var rt = LuauFlowWorld.Get(key)?.Current;
    if (rt == null) return;
    if (rt.TryGetStats(out var stats))
        Debug.Log($"World {key} VM {stats.VMBytes} B, native {stats.NativeStepNanoseconds} ns");
    if (rt.TryGetResourceStats(out var limits))
        Debug.Log($"Entities {limits.Entities.Current}, peak {limits.Entities.Peak}, denied intents {limits.IntentDenials}");
    if (rt.TryGetFaultInfo(out var fault) && fault.Kind != LfFaultKind.None)
        Debug.LogError($"World {key}/{fault.RuntimeId} frame {fault.FrameIndex} {fault.Phase} {fault.Text}");
}
```

Formatting logs allocates strings. For steady-state measurements, collect raw values and format them afterwards. ECS reports receipt drain in `LastDrainTicks` and main-thread job waits in `LastWaitTicks`.

<a name="player"></a>

## 6.11 Player builds and IL2CPP stripping

1. Run the example in the Editor and check that `@game/main` and the bundled aliases load. Select a Windows x86_64 Player with Mono or IL2CPP. To reproduce the stripping check, use IL2CPP and set Managed Stripping Level to **High**.
2. [LuauFlowBuildProcessor](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Editor/LuauFlowBuildProcessor.cs) derives from `BuildPlayerProcessor`. It adds `.luau` files from `Scripts~/LuauFlow` and `Scripts~/Generated` to the Player with `AddAdditionalPathToStreamingAssets`. The project provides its own scripts through StreamingAssets.
3. The same extension supplies [Linker~/link.xml](https://github.com/LuauFlow/LuauFlowUnity/blob/v0.2.0/Packages/com.luauflow.core/Linker~/link.xml) through `IUnityLinkerProcessor`. Keep SDK files in the package.
4. Verify both [script locations](#world) and the Win64 native library in the build. Launch the Player. The cube example logs `LF_AGENT_DONE` when it reaches the destination.

<a name="validation"></a>

## 6.12 Sync from source and validate

Git UPM users can skip compilation. For local builds use sibling checkouts at [`LuauFlow/`](https://github.com/LuauFlow/LuauFlow) and [`LuauFlowWorkspace/LuauFlowUnity/`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0). Install CMake 3.28+, a C++20 toolchain, Python, .NET 10 SDK and the .NET 8 runtime. On Windows use an x64 VS developer shell with an MSVC ABI toolchain. Run these commands from the workspace root.

```sh
git clone https://github.com/LuauFlow/LuauFlow.git LuauFlow
git clone --branch v0.2.0 https://github.com/LuauFlow/LuauFlowUnity.git LuauFlowWorkspace/LuauFlowUnity
python LuauFlow/Tools/RunHostTests.py
python LuauFlow/Tools/SyncToUnity.py --copy --clean --target MyUnityProject
```

In a fresh target project, `--source` replaces the managed DLLs with sources. `--without-entities` selects Core and Object only. `--bundle` requires both native libraries and adds the generator and Core YAML files. SDK maintainers can use `--refresh-sdk` to refresh dependencies matching the exact Git baseline in the Unity checkout. Normal sync protects unowned files and local edits.

For local development, point [SyncToUnity.py](../../Tools/SyncToUnity.py) at a separate project with `--target`. Use `--copy --clean` in CI. Choose one package source per project, either Git UPM or embedded packages.

Run [RunHostTests.py](../../Tools/RunHostTests.py) above on Win64 first to produce the baseline. Substitute your Editor path below. [RunUnityValidation.py](../../Tools/RunUnityValidation.py) creates isolated projects and fetches the matching [Object fixtures](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.object/Tests~) and [ECS fixtures](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities/Tests~) from the tag.

```powershell
$editor = "C:/Program Files/Unity/Hub/Editor/6000.3.18f1/Editor/Unity.exe"
python LuauFlow/Tools/RunUnityValidation.py --editor "$editor" --version 6000.3.18f1 --git-ref v0.2.0
python LuauFlow/Tools/RunUnityValidation.py --editor "$editor" --version 6000.3.18f1 --git-ref v0.2.0 --mixed
```

The first validation command builds Object with Mono and IL2CPP. The second exercises mixed hosts with IL2CPP High. For 2022.3.14f1 run only the first, replacing both the path and version. Use `--source` and `--git-ref` separately. Check `LF_GIT`, `LF_BUILD Succeeded` and `LF_PLAYER_PASS` and inspect Build.log and Player.log in the run directory under `build/ValidationReports`.

<a name="troubleshooting"></a>

## 6.13 Troubleshooting, upgrades and removal

- **Player module missing.** Check aliases, case and [build output](#player). Keep project files under `Scripts/Game`.
- **Native library missing or ABI mismatch.** Check x86_64 import settings for `luauflow.dll` on Win64 or `libluauflow.so` on Linux. Confirm ownership and back up conflicting copies before removing them. Close Editors that hold native library locks before upgrading.
- **No actions.** Check the Agent script name, executor capabilities, Runtime.State and LastError. If you see `World already started or transitioning`, check for duplicate default bootstraps or reused `RuntimeKey` values. Remove any embedded copy of the same Git package after preserving local changes.
- **Upgrade from 0.1.x.** Change the Git URL suffix for every installed LuauFlow package to `#v0.2.0` in `Packages/manifest.json`. Preserve unrelated dependencies. After Unity resolves the packages, check the versions and commit as described in [the installation steps](#install). Existing default-world bootstraps still work.
- **Uninstall.** Call `LuauFlowWorld.ShutdownAll()`, remove project code and asmdef references to the adapters, then remove optional hosts before Core. Keep your own Game scripts.

---

[Previous · Unreal Engine Integration](05-UE-Integration.md) · [Contents](../README.md) · [Next · Advanced Topics](07-Advanced-Topics.md)

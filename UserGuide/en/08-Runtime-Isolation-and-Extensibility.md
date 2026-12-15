# 08 · Runtime isolation and extensibility

**English** · [简体中文](../zh-CN/08-Runtime-Isolation-and-Extensibility.md) · [Contents](../README.md)

## Choose the boundary

Consider two rooms simulated in a single engine world. They can read identical script files while maintaining independent VMs, module caches, names, action catalogs, queries, clocks, budgets and fault states. Keep entities that share a blackboard or action authority in one runtime. Create another runtime when a room needs a different policy, timestep or restart schedule.

Install [Unity SDK `v0.2.0`](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) as described in [chapter 07](07-Unity-Integration.md) to use multiple runtimes, policies and resource limits. The example below needs Core and Object. The packages include matching native libraries, managed assemblies and engine adapters. Keep these in sync if you build from source. Older native libraries support the default path. Explicitly requesting a missing feature fails.

| Identity | Use |
|---|---|
| `RuntimeKey` | Host-defined uint32 key. Zero selects the default. An unknown explicit key fails lookup. |
| `RuntimeId` | Local boot generation. It changes on reboot. Keep it out of persistent and network identities. |
| `RuntimeEntityRef` | Pair of RuntimeId and full Handle for validating ownership across instances. |
| `ActionTicket` | Return the immutable ticket issued at dispatch. Never reconstruct a ticket from the current binding. |

## Start another Unity Object world

Set up the default world using [chapter 07](07-Unity-Integration.md). Place this helper in an assembly referencing Core and Object. Call `Simulations.StartSecond(scriptsRoot)` once with a directory containing `Game/main.luau`. Both rooms may use the same entry name. The package still supplies the framework and generated protocol.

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

## C++ and Unreal Engine

Call the helper below after registering roots and schemas and before Boot. Stop on failure. The runtime copies the lists. Keep native callback `UserData` and its owner alive for the lifetime of the callbacks.

```cpp
#include "luauflow/runtime.hpp"

bool Configure(lf::Runtime& room)
{
    const char* roots[] = {"@game/", "@luauflow/", "@luauflow-gen/"};
    lf::RuntimePolicy policy;
    policy.Load = lf::ScriptLoadPolicy::SourceOnly;
    policy.RestrictModules = true;
    policy.Modules = roots;
    policy.Limits.MaxEntities = 256;
    policy.Limits.MaxQueriesPerStep = 128;
    return room.SetPolicy(policy);
}
```

In UE, get the registry from `World->GetSubsystem<ULuauFlowSubsystem>()`. `CreateRuntime(7)` reserves an unbooted context. Bind its `OnConfigureRuntimeDelegate`, call `SetPolicy` on the `FLuauFlowRuntimeBootContext`, then start the context with `BootWithConfig`. The default configuration delegate belongs to key 0. Manage the new context through `FindRuntime(7)`, `RestartRuntime(7)` and `DestroyRuntime(7)`.

- Set the matching key on components, Virtual bindings and Mass traits. GAS resolves the owning Actor. Mass freezes fragment permissions for the processing graph. Adding a runtime cannot widen that graph.
- Reset or destroy on the game thread outside Mass processing. If producers are active, retry at a legal barrier. Unbind a host before creating a new entity in another runtime. Actor to Mass `Rebind` stays within one instance.
- In PIE, use `luauflow.PIEInstance 0` and `luauflow.RuntimeKey 7` before debugging, exporting types or reloading. PIE index `-1` considers all eligible worlds. DAP attaches to one of them, so select an explicit PIE index for multiple worlds.

## Policies, budgets and faults

| API | Contract |
|---|---|
| `Modules` and `CheckModule` | Check canonical paths before cache lookup. Match exact modules or directories ending in `/`. Include both entry and dependencies. Scripts in a VM trust each other. |
| `Queries` and `Intents` | Set the corresponding `Restrict*` flags in C++. In C#, `null` keeps defaults and an empty list denies optional capabilities. Supply registered query names and intent message IDs. |
| `AuthorizeIntent` | Inspect the subject and resolved payload only during the callback. Native callbacks return 1 to allow, 0 to deny or a negative value on error. A denied live async action receives one Failed result. Valid CancelAction controls still reach the owner. |
| `Load` and `ValidateScript` | Legacy retains host behavior. SourceOnly accepts source. VerifiedBytecodeOnly and PreferVerifiedBytecode require a trusted validator. `ILuauFlowScriptSourceEx.Read` distinguishes Found, Missing and Error. Only Missing in the preference mode permits fallback. A failed validation stops the load. |
| `Limits` | Zero leaves a new limit disabled. Safepoints are metered separately for Boot, reload and each step. Budget module bytes, module count, dependency depth, entities, queries, inbound and outbound messages and interned names separately. Enforce read limits inside the VFS before allocation as well. |

Use reproducible rules for lockstep. Dynamic authorization is prohibited. Give external static load rules a stable `RulesHash`. Compare schema, action catalog and policy hashes and keep scripts, seeds, input order and timesteps consistent. A deterministic staging batch over the remaining quota rejects all business events in that batch, independent of worker sharding. Receipts and lifecycle records have reserved paths. Legacy recordings require the compatible default policy.

Inspect usage, peaks, rejections and the first offending frame with `TryGetResourceStats`. On failed boot or outbound overflow read `TryGetFaultInfo` for the first fault, stage, frame, limit and diagnostic. Stop accepting work, close the borrow window, finish the affected workers and detach callbacks. The project chooses when to restart. Copy cross-instance events into values and deliver them at the receiver’s next legal boundary. Never advance another runtime inside a step or reverse callback.

See [policy.hpp](../../include/luauflow/policy.hpp) and the [C ABI](../../include/luauflow/c_api.h). Probe extensions with `lf_get_runtime_features` and initialize Size and Version as specified by the header. ABI 1, WireVersion 1, Handle and ticket layouts remain compatible.

[Previous · Unity integration](07-Unity-Integration.md) · [Contents](../README.md)

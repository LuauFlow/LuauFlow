# 01 · Overview

**English** · [简体中文](../zh-CN/01-Overview.md) · [Contents](../README.md)

[Introduction](#overview) · [Paths](#routes) · [Capabilities](#capabilities) · [Uses](#use-cases) · [Glossary](#glossary)

<a name="overview"></a>

## 1.1 What Is LuauFlow?

**LuauFlow** runs behaviour scripts in Luau. For example, a guard issues `MoveTo`, the project navigation system moves the guard, and the executor reports the result with the action ticket. Hosts that share the protocol and action semantics can reuse the script.

Each logical step batches events and intents to reduce per-entity calls across the language boundary. The three layers divide the work as follows.

- **Binary Buffer Protocol & Core Runtime (`LuauFlow`)**: Defines strongly typed Luau ↔ C++ (and C#) wire schemas once in `*.buffer.yaml`, exchanges entire frames of events and intents in a single `lua_resume`, and layers built-in HFSM, coroutine scheduling, and async completion contracts on top.
- **Host integration**. [`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin) binds Actors and Mass. [LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0) connects GameObjects and Unity Entities through the C# hosts. Each adapter handles lifecycle, handle resolution, frame driving and intent routing.
- **Project Layer**: Interprets high-level intents, executes concrete actions, and reports completion results (player actions, NPC navigation, vehicle control, ability systems, or lockstep simulation).

<a name="routes"></a>

## 1.2 Choose a reading path

| Goal | Suggested chapters |
|---|---|
| Understand the framework | [01 · Overview](01-Overview.md) → [02 · Architecture](02-Architecture.md) |
| Write Luau behaviours | [03 · Getting Started](03-Getting-Started.md) → [04 · Luau Scripting](04-Luau-Scripting.md) |
| Integrate Unreal Engine | [03 · Getting Started](03-Getting-Started.md) → [04 · Luau Scripting](04-Luau-Scripting.md) → [05 · Unreal Engine Integration](05-UE-Integration.md) |
| Integrate Unity | [04 · Luau Scripting](04-Luau-Scripting.md) → [06 · Unity Integration](06-Unity-Integration.md) |
| Embed in another engine | [02 · Architecture](02-Architecture.md) → [03 · Getting Started](03-Getting-Started.md) → [07 · Advanced Topics](07-Advanced-Topics.md) |
| Isolate runtimes and reproduce simulations | [02 · Architecture](02-Architecture.md) → [07 · Advanced Topics](07-Advanced-Topics.md) |

<a name="capabilities"></a>

## 1.3 Capabilities Summary

| Area | Highlights |
| --- | --- |
| **Luau ↔ C++ Binary Buffer Protocol (`schema: 1`)** | Define cross-boundary schemas once in [`*.buffer.yaml`](../../Protocols)—supporting fixed POD messages plus `struct`, `oneof`, bounded `repeated` (`max_count`), strictly-ascending bounded `map<K, V>`, and declarative `required` handles. [`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py) generates C++20 headers, Luau `buffer` codecs, and zero-GC / zero-`unsafe` `Span<byte>` C# (`.NET Standard 2.1`) codecs with auto-generated `ValidatePayload`, `VisitHandles`, and 64-bit FNV-1a `SchemaHash` verification |
| **Single Orchestration Crossing / Frame + Opt-In Sync Numeric Eval** | Dual binary buffers (`Inbound` Host→Luau events, `Outbound` Luau→Host intents) process an entire frame's entity batch in one orchestration `lua_resume` (`< 1 KB/frame` steady-state Luau GC allocation). Non-deterministic authoritative worlds may opt into restricted synchronous numeric formula evaluation (`lua_pcall`) inside an isolated read-only formula thread with an AST whitelist and independent safepoint budget |
| **Engine-Agnostic C++20 Core & C ABI** | `namespace lf` with no exceptions, no RTTI, and zero engine dependencies; includes a flat C ABI ([`luauflow/c_api.h`](../../include/luauflow/c_api.h)) for C/C++/Rust/C# embedding and synchronous numeric formula calls |
| **Built-in `--!strict` Behavior Framework** | [`@luauflow/hfsm`](../../Scripts/LuauFlow/hfsm.luau) (declarative HFSM), [`@luauflow/scheduler`](../../Scripts/LuauFlow/scheduler.luau) (pooled coroutines, async actions & reliable reserved terminal delivery), [`@luauflow/actions`](../../Scripts/LuauFlow/actions.luau) (generic movement helpers), [`@luauflow/presentation`](../../Scripts/LuauFlow/presentation.luau) (optional 16-byte POD state mirror) |
| [Unreal Engine hosts](05-UE-Integration.md) | Combine Core, Actor and Mass with GAS, standard Mass traits or the Actor ↔ Mass bridge. Rebinding within a runtime keeps the EntityId and blackboard and advances HostEpoch. |
| [Unity hosts](06-Unity-Integration.md) | Install Core, Object and Entities as needed. Hosts in one runtime share a VM and clock. |
| [Isolation and extensibility](07-Advanced-Topics.md#isolation) | Run separate VMs, access policies, budgets and recovery procedures in one engine world. |
| [Determinism](07-Advanced-Topics.md#determinism) | Fixed steps, AST validation, 53-bit fixed point, per-entity `Xoshiro256**` streams, frame hashes and replay diagnostics. |
| Development tools | [UE tools](05-UE-Integration.md#tools) include type export, DAP and VisLog. [Unity tools](06-Unity-Integration.md#tools) cover reload, statistics, builds and validation. |

<a name="use-cases"></a>

## 1.4 Target Use Cases

- **High-Performance C++ ↔ Luau Scripting Communication Layer**: Replace chatty per-property reflection/FFI bindings with strongly typed, batched binary Buffer protocols for high-frequency gameplay events and commands.
- **Cross-Unit Behavior Orchestration (Players / NPCs / Vehicles / Abilities / Interactables)**: Write linear, readable player climb/vault flows, NPC patrol/chase, vehicle state machines, ability combos, and world interactions with HFSM + coroutines and iterate live in PIE via atomic hot reload.
- **Large Crowds / Urban Traffic / Battlefield Units (2,000+ Entities)**: Drive thousands of ECS units with LOD promotion/demotion across host representations (for example, using `LuauFlowMass` in UE and promoting nearby units to full Actors via `LuauFlowMassActorBridge`).
- **Server-Authoritative Multiplayer Logic**: Run the Luau VM exclusively on Dedicated Servers (`LuauFlowEditor` is strictly excluded from Server builds) and replicate compact 16-byte `SyncedState` snapshots.
- **RTS / Lockstep Multiplayer / Headless C++ Simulations**: Enable `CoreDeterministic` mode and `CoreDeterminism` protocol for bit-exact cross-platform simulation and desync bisecting, or link `LuauFlow` directly via CMake with zero Unreal Engine dependency.

---

<a name="glossary"></a>

## 1.5 Core Glossary

| Term | Meaning |
| --- | --- |
| **Core** | The engine-agnostic C++20 runtime, C ABI, built-in Luau framework, and protocol tooling under `LuauFlow/` |
| **Host** | The entity carrier, such as an Actor, Mass entity, GameObject or Unity entity. |
| **RuntimeKey / RuntimeId** | The key selects a logical world. The ID identifies its current generation. Key 0 is the default. |
| **Handle / EntityId** | The low 48 bits of a 64-bit handle identify an entity within a runtime. Keep its RuntimeId when storing a reference across worlds. |
| **Inbound / Outbound** | The host batches events for Luau, which in turn emits intents. |
| **Step / StepDriver** | One driver advances each runtime according to its own logical frame sequence. |
| **ActionToken & HostEpoch** | Monotonic per-action token and per-rebind epoch counter that eliminate ghost/stale completion callbacks |
| **ActionTicket** | Immutable `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)` issued when dispatching an async intent; required to call `SubmitActionDone` |
| **Executor** | Per-entity project implementation (`ILuauFlowActorIntentExecutor` / `ILuauFlowMassIntentExecutor` / `ILuauFlowVirtualIntentExecutor`) that declares supported intent IDs and performs the concrete action |
| **ScriptBinding (Virtual)** | `ULuauFlowScriptBinding` in `LuauFlowRuntime`, allowing non-Actor UObject hosts (such as `UWorldSubsystem` or `UAbilityTask_RunLuauScript`) to own a `Virtual` Luau entity lifecycle |
| **Numeric Formula** | A pure Luau numeric function (`return function(...): number`) executed synchronously via `lua_pcall` inside an isolated read-only thread during `{Idle, Dispatching}` windows on non-deterministic authoritative worlds |
| **SchemaHash** | 64-bit FNV-1a fingerprint shared by C++, Luau, and C# generated codecs to guarantee wire-layout agreement |

---

[Contents](../README.md) · [Next · Architecture](02-Architecture.md)

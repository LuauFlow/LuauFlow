# 01 · Overview

**English** | [简体中文](../zh-CN/01-Overview.md) | [Table of Contents](../README.md)

---

## 1. What Is LuauFlow?

**LuauFlow** is a **cross-engine Luau behavior orchestration and scripting integration core powered by binary buffer protocols**. It consists of a **100% engine-agnostic C++20 core ([`LuauFlow`](../../README.md))** and a **modular plugin suite for Unreal Engine 5.8+ ([`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin))**. The plugins also target compatibility with UE 5.4–5.7.

Traditional C++/script integration architectures typically suffer from two structural bottlenecks:
1. **Cross-boundary call storms**: Each entity crosses the C++/script boundary multiple times per frame to read properties or invoke engine callbacks, quickly saturating FFI, reflection, and GC budgets when scaling to hundreds of Actors or thousands of ECS entities.
2. **Tight host coupling**: Scripts call engine-specific APIs directly (such as a specific movement component, AnimBP, or networking stack), making logic impossible to reuse across player characters, NPCs, vehicles, ECS crowds (such as UE Mass, Unity DOTS, or custom ECS), headless servers, or deterministic lockstep simulations.

LuauFlow resolves both issues through a **bidirectional binary Buffer communication protocol** and a strict **three-layer separation of responsibilities**:

- **Binary Buffer Protocol & Core Runtime (`LuauFlow`)**: Defines strongly typed Luau ↔ C++ (and C#) wire schemas once in `*.buffer.yaml`, exchanges entire frames of events and intents in a single `lua_resume`, and layers built-in HFSM, coroutine scheduling, and async completion contracts on top.
- **Host integration**. [`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin) binds Actors and Mass. [LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.1.0) connects GameObjects and Unity Entities through the C# hosts. Each adapter handles lifecycle, handle resolution, frame driving and intent routing.
- **Project Layer**: Interprets high-level intents, executes concrete actions, and reports completion results (player actions, NPC navigation, vehicle control, ability systems, or lockstep simulation).

The exact same Luau script can control different unit types and host representations without modification.

---

## 2. Capabilities Summary

| Area | Highlights |
| --- | --- |
| **Luau ↔ C++ Binary Buffer Protocol (`schema: 1`)** | Define cross-boundary schemas once in [`*.buffer.yaml`](../../Protocols)—supporting fixed POD messages plus `struct`, `oneof`, bounded `repeated` (`max_count`), strictly-ascending bounded `map<K, V>`, and declarative `required` handles. [`LuauFlowBufferGen.py`](../../Tools/LuauFlowBufferGen.py) generates C++20 headers, Luau `buffer` codecs, and zero-GC / zero-`unsafe` `Span<byte>` C# (`.NET Standard 2.1`) codecs with auto-generated `ValidatePayload`, `VisitHandles`, and 64-bit FNV-1a `SchemaHash` verification |
| **Single Orchestration Crossing / Frame + Opt-In Sync Numeric Eval** | Dual binary buffers (`Inbound` Host→Luau events, `Outbound` Luau→Host intents) process an entire frame's entity batch in one orchestration `lua_resume` (`< 1 KB/frame` steady-state Luau GC allocation). Non-deterministic authoritative worlds may opt into restricted synchronous numeric formula evaluation (`lua_pcall`) inside an isolated read-only formula thread with an AST whitelist and independent safepoint budget |
| **Engine-Agnostic C++20 Core & C ABI** | `namespace lf` with no exceptions, no RTTI, and zero engine dependencies; includes a flat C ABI ([`luauflow/c_api.h`](../../include/luauflow/c_api.h)) for C/C++/Rust/C# embedding and synchronous numeric formula calls |
| [07 · Unity Integration](./07-Unity-Integration.md) | Core, Object and Entities packages. Two host types can share one VM, driver and action contract. |
| [08 · Runtime isolation and extensibility](./08-Runtime-Isolation-and-Extensibility.md) | Multiple instances, module access, authorization, resource limits and recovery |
| **Built-in `--!strict` Behavior Framework** | [`@luauflow/hfsm`](../../Scripts/LuauFlow/hfsm.luau) (declarative HFSM), [`@luauflow/scheduler`](../../Scripts/LuauFlow/scheduler.luau) (pooled coroutines, async actions & reliable reserved terminal delivery), [`@luauflow/actions`](../../Scripts/LuauFlow/actions.luau) (generic movement helpers), [`@luauflow/presentation`](../../Scripts/LuauFlow/presentation.luau) (optional 16-byte POD state mirror) |
| **Modular UE 5.8+ Plugin Suite** | Required [`LuauFlowCore`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowCore) (including shared Virtual `ULuauFlowScriptBinding` for `UWorldSubsystem` / `UGameplayAbility`) + opt-in host plugins [`LuauFlowActor`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActor) / [`LuauFlowMass`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMass) + disabled-by-default extensions [`LuauFlowActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowActorGAS) (`UAbilityTask_RunLuauScript`, `ApplyEffectToTarget`, `ULuauFlowGameplayEffectExecutionCalculation`), [`LuauFlowMassStandard`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassStandard), [`LuauFlowMassActorBridge`](https://github.com/LuauFlow/LuauFlowUEPlugin/tree/main/LuauFlowMassActorBridge) |
| **Lossless Object ↔ ECS Rebinding** | Dynamically migrate live entities between Object and ECS hosts (e.g., UE Actor ↔ Mass) while preserving the 48-bit `EntityId` and blackboard, incrementing `HostEpoch` to filter stale host completions |
| **Networking & Bit-Exact Determinism** | Three orthogonal networking dimensions plus an optional deterministic sandbox (AST guard, 53-bit fixed-point math, per-entity Xoshiro256\*\* PRNG, per-frame hash ring, binary replay & desync dump), verified bit-identical over 10,000 frames across Win64 MSVC and Linux GCC |
| **Full Editor Tooling** | Dependency-graph atomic hot reload (preserving blackboards with rollback on error), Unreal Visual Logger timeline & 3D intent markers, `luau-lsp` type export, VSCode TCP DAP debugging, and `.luauc` bytecode-only packaging |

---

## 3. Target Use Cases

- **High-Performance C++ ↔ Luau Scripting Communication Layer**: Replace chatty per-property reflection/FFI bindings with strongly typed, batched binary Buffer protocols for high-frequency gameplay events and commands.
- **Cross-Unit Behavior Orchestration (Players / NPCs / Vehicles / Abilities / Interactables)**: Write linear, readable player climb/vault flows, NPC patrol/chase, vehicle state machines, ability combos, and world interactions with HFSM + coroutines and iterate live in PIE via atomic hot reload.
- **Large Crowds / Urban Traffic / Battlefield Units (2,000+ Entities)**: Drive thousands of ECS units with LOD promotion/demotion across host representations (for example, using `LuauFlowMass` in UE and promoting nearby units to full Actors via `LuauFlowMassActorBridge`).
- **Server-Authoritative Multiplayer Logic**: Run the Luau VM exclusively on Dedicated Servers (`LuauFlowEditor` is strictly excluded from Server builds) and replicate compact 16-byte `SyncedState` snapshots.
- **RTS / Lockstep Multiplayer / Headless C++ Simulations**: Enable `CoreDeterministic` mode and `CoreDeterminism` protocol for bit-exact cross-platform simulation and desync bisecting, or link `LuauFlow` directly via CMake with zero Unreal Engine dependency.

---

## 4. Core Glossary

| Term | Meaning |
| --- | --- |
| **Core** | The engine-agnostic C++20 runtime, C ABI, built-in Luau framework, and protocol tooling under `LuauFlow/` |
| **Host** | The engine-side entity carrier (UE Actor, UE Mass Entity, or custom simulation object) |
| **Handle / EntityId** | 64-bit value handle: upper 8 bits = `HostType` (Object / ECS / Virtual / Custom — mapped to Actor / Mass / Virtual / Custom in UE), lower 48 bits = stable logical `EntityId` preserved across host rebinding |
| **Inbound / Outbound** | `Inbound` = Host→Luau event stream; `Outbound` = Luau→Host intent stream |
| **Step / StepDriver** | Once-per-logic-frame runtime advance; each runtime binds exactly one exclusive `StepDriver` (`DefaultWorldTick`, `MassPhase`, or `ExternalLogicFrame`) |
| **ActionToken & HostEpoch** | Monotonic per-action token and per-rebind epoch counter that eliminate ghost/stale completion callbacks |
| **ActionTicket** | Immutable `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)` issued when dispatching an async intent; required to call `SubmitActionDone` |
| **Executor** | Per-entity project implementation (`ILuauFlowActorIntentExecutor` / `ILuauFlowMassIntentExecutor` / `ILuauFlowVirtualIntentExecutor`) that declares supported intent IDs and performs the concrete action |
| **ScriptBinding (Virtual)** | `ULuauFlowScriptBinding` in `LuauFlowRuntime`, allowing non-Actor UObject hosts (such as `UWorldSubsystem` or `UAbilityTask_RunLuauScript`) to own a `Virtual` Luau entity lifecycle |
| **Numeric Formula** | A pure Luau numeric function (`return function(...): number`) executed synchronously via `lua_pcall` inside an isolated read-only thread during `{Idle, Dispatching}` windows on non-deterministic authoritative worlds |
| **SchemaHash** | 64-bit FNV-1a fingerprint shared by C++, Luau, and C# generated codecs to guarantee wire-layout agreement |

---

Next: [02 · Architecture](./02-Architecture.md)

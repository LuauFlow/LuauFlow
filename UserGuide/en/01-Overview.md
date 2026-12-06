# 01 · Overview

**English** | [简体中文](../zh-CN/01-Overview.md) | [Table of Contents](../README.md)

---

## 1. What Is LuauFlow?

**LuauFlow** is a **cross-engine Luau behavior orchestration and scripting integration core powered by binary buffer protocols**. It consists of a **100% engine-agnostic C++20 core (`LuauFlow`)** and a **modular Unreal Engine 5.8 (5.4–5.8 compatible) plugin suite (`LuauFlowUEPlugin`)**.

Traditional C++/script integration architectures typically suffer from two structural bottlenecks:
1. **Cross-boundary call storms**: Each entity crosses the C++/script boundary multiple times per frame to read properties or invoke engine callbacks, quickly saturating FFI, reflection, and GC budgets when scaling to hundreds of Actors or thousands of ECS entities.
2. **Tight host coupling**: Scripts call engine-specific APIs directly (such as a specific movement component, AnimBP, or networking stack), making logic impossible to reuse across player characters, NPCs, vehicles, Mass ECS crowds, headless servers, or deterministic lockstep simulations.

LuauFlow resolves both issues through a **bidirectional binary Buffer communication protocol** and a strict **three-layer separation of responsibilities**:

- **Binary Buffer Protocol & Core Runtime (`LuauFlow`)**: Defines strongly typed Luau ↔ C++ (and C#) wire schemas once in `*.buffer.yaml`, exchanges entire frames of events and intents in a single `lua_resume`, and layers built-in HFSM, coroutine scheduling, and async completion contracts on top.
- **Host Integration Layer (`LuauFlowUEPlugin` or Custom Host)**: Connects the protocol and runtime to a host (UE Actors, UE Mass Entities, or a custom C++/C# engine—handling entity lifecycle, handle resolution, frame stepping, and routing).
- **Project Layer**: Interprets high-level intents, executes concrete actions, and reports completion results (player actions, NPC navigation, vehicle control, ability systems, or lockstep simulation).

The exact same Luau script can control different unit types and host representations without modification.

---

## 2. Capabilities Summary

| Area | Highlights |
| --- | --- |
| **Luau ↔ C++ Binary Buffer Protocol** | Define cross-boundary schemas once in `*.buffer.yaml`; `LuauFlowBufferGen.py` generates `#pragma pack(1)` C++20 headers, Luau `buffer` codecs, and zero-GC `Span<byte>` C# (`.NET Standard 2.1`) codecs with 64-bit FNV-1a `SchemaHash` verification |
| **Single Boundary Crossing / Frame** | Dual binary buffers (`Inbound` Host→Luau events, `Outbound` Luau→Host intents) process an entire frame's entity batch in one `lua_resume`, keeping steady-state Luau GC allocation `< 1 KB/frame` |
| **Engine-Agnostic C++20 Core & C ABI** | `namespace lf` with no exceptions, no RTTI, and zero engine dependencies; includes a flat C ABI (`luauflow/c_api.h`) for C/C++/Rust/C# embedding |
| **Built-in `--!strict` Behavior Framework** | `@luauflow/hfsm` (declarative HFSM), `@luauflow/scheduler` (pooled coroutines & async actions), `@luauflow/actions` (generic movement helpers), `@luauflow/presentation` (optional 16-byte POD state mirror) |
| **Modular UE 5.4–5.8 Plugin Suite** | Required `LuauFlowCore` + opt-in host plugins `LuauFlowActor` / `LuauFlowMass` + disabled-by-default extensions `LuauFlowActorGAS`, `LuauFlowMassStandard`, `LuauFlowMassActorBridge` |
| **Lossless Actor ↔ Mass Rebinding** | Dynamically migrate live entities between Actor and Mass while preserving the 48-bit `EntityId` and blackboard, incrementing `HostEpoch` to filter stale host completions |
| **Networking & Bit-Exact Determinism** | Three orthogonal networking dimensions plus an optional deterministic sandbox (AST guard, 53-bit fixed-point math, per-entity Xoshiro256\*\* PRNG, per-frame hash ring, binary replay & desync dump), verified bit-identical over 10,000 frames across Win64 MSVC and Linux GCC |
| **Full Editor Tooling** | Dependency-graph atomic hot reload (preserving blackboards with rollback on error), Unreal Visual Logger timeline & 3D intent markers, `luau-lsp` type export, VSCode TCP DAP debugging, and `.luauc` bytecode-only packaging |

---

## 3. Target Use Cases

- **High-Performance C++ ↔ Luau Scripting Communication Layer**: Replace chatty per-property reflection/FFI bindings with strongly typed, batched binary Buffer protocols for high-frequency gameplay events and commands.
- **Cross-Unit Behavior Orchestration (Players / NPCs / Vehicles / Abilities / Interactables)**: Write linear, readable player climb/vault flows, NPC patrol/chase, vehicle state machines, ability combos, and world interactions with HFSM + coroutines and iterate live in PIE via atomic hot reload.
- **Large Crowds / Urban Traffic / Battlefield Units (2,000+ Entities)**: Drive thousands of Mass ECS units with `LuauFlowMass`, promoting nearby units to full Actors (`LuauFlowMassActorBridge`) and demoting distant ones back to Mass.
- **Server-Authoritative Multiplayer Logic**: Run the Luau VM exclusively on Dedicated Servers (`LuauFlowEditor` is strictly excluded from Server builds) and replicate compact 16-byte `SyncedState` snapshots.
- **RTS / Lockstep Multiplayer / Headless C++ Simulations**: Enable `CoreDeterministic` mode and `CoreDeterminism` protocol for bit-exact cross-platform simulation and desync bisecting, or link `LuauFlow` directly via CMake with zero Unreal Engine dependency.

---

## 4. Core Glossary

| Term | Meaning |
| --- | --- |
| **Core** | The engine-agnostic C++20 runtime, C ABI, built-in Luau framework, and protocol tooling under `LuauFlow/` |
| **Host** | The engine-side entity carrier (UE Actor, UE Mass Entity, or custom simulation object) |
| **Handle / EntityId** | 64-bit value handle: upper 8 bits = `HostType` (Actor / Mass / Virtual / Custom), lower 48 bits = stable logical `EntityId` preserved across host rebinding |
| **Inbound / Outbound** | `Inbound` = Host→Luau event stream; `Outbound` = Luau→Host intent stream |
| **Step / StepDriver** | Once-per-logic-frame runtime advance; each runtime binds exactly one exclusive `StepDriver` (`DefaultWorldTick`, `MassPhase`, or `ExternalLogicFrame`) |
| **ActionToken & HostEpoch** | Monotonic per-action token and per-rebind epoch counter that eliminate ghost/stale completion callbacks |
| **ActionTicket** | Immutable `FLuauFlowActionTicket(RuntimeId, Handle, Token, StartEpoch)` issued when dispatching an async intent; required to call `SubmitActionDone` |
| **Executor** | Per-entity project implementation (`ILuauFlowActorIntentExecutor` / `ILuauFlowMassIntentExecutor`) that declares supported intent IDs and performs the concrete action |
| **SchemaHash** | 64-bit FNV-1a fingerprint shared by C++, Luau, and C# generated codecs to guarantee wire-layout agreement |

---

Next: [02 · Architecture](./02-Architecture.md)

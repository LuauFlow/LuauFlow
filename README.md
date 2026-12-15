# LuauFlow

**English** | [简体中文](./README.zh-CN.md)

[![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](./LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](./CMakeLists.txt)
[![Luau](https://img.shields.io/badge/Luau-0.750-blueviolet.svg)](./Tools/luau_version.json)
[![Unreal Engine](https://img.shields.io/badge/UE%20Plugin-5.8%2B-313131.svg)](./UserGuide/en/05-UE-Integration.md)
[![.NET Standard](https://img.shields.io/badge/.NET%20Standard-2.1%20Protocol-512BD4.svg)](./csharp/LuauFlow.Protocol)

> **Cross-engine Luau behavior orchestration and scripting integration core powered by binary buffer protocols — featuring a Luau ↔ C++20 batched wire protocol, `--!strict` HFSM/coroutine runtime, deterministic lockstep subsystem, and multi-target code generator.**

LuauFlow combines a **high-performance Luau ↔ C++ binary communication protocol** with a **three-layer architecture** that decouples scripting, host binding, and concrete execution across players, NPCs, vehicles, abilities, ECS crowds (e.g., UE Mass, Unity DOTS, or custom ECS), and simulations:

- **Binary Buffer Protocol & Core Runtime (this repository)**: 100% engine-agnostic C++20 runtime (no exceptions, no RTTI) + flat C ABI ([`include/luauflow/c_api.h`](./include/luauflow/c_api.h)) + Luau 0.750 VM + multi-target [`*.buffer.yaml`](./Protocols) (`schema: 1`) code generator (C++ / Luau / C# `.NET Standard 2.1`) + built-in `--!strict` HFSM & coroutine scheduler + optional restricted synchronous numeric formula evaluator + deterministic lockstep subsystem.
- **Unreal Engine Plugin Suite ([LuauFlowUEPlugin](https://github.com/LuauFlow/LuauFlowUEPlugin))**: Modular plugins for Unreal Engine 5.8+ (`LuauFlowCore` with shared Virtual `ULuauFlowScriptBinding`, `LuauFlowActor`, `LuauFlowMass`, plus opt-in extensions `LuauFlowActorGAS` with `UAbilityTask_RunLuauScript` / `ApplyEffectToTarget` / `ULuauFlowGameplayEffectExecutionCalculation`, `LuauFlowMassStandard`, `LuauFlowMassActorBridge`) that bind scripts to Actors, Subsystems, Abilities, or Mass Entities without forcing any movement, animation, or networking stack. The plugins also target compatibility with UE 5.4–5.7.
- **C# hosts and Unity**. [`LuauFlow.Runtime`](./csharp/LuauFlow.Runtime) calls the shared native library through ABI 1. Independent Object and ECS hosts connect to GameObjects and Unity Entities through [LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0). See the [C# sources](./csharp) and [Unity Integration](./UserGuide/en/07-Unity-Integration.md).
- **Project Layer**: Defines custom game protocols (`0x8000..0xFFFF`), interprets high-level intents (movement, actions, abilities, vehicle controls, interactions) via per-entity executors, and submits immutable completion tickets back to the runtime.

---

## Key Features

- **High-Performance Luau ↔ C++ Binary Buffer Protocol (`schema: 1`)**: Define cross-boundary events (`Inbound`) and intents (`Outbound`) once in `*.buffer.yaml`—supporting fixed POD messages as well as `struct`, `oneof`, bounded `repeated` (`max_count`), strictly-ascending bounded `map<K, V>`, and declarative `required` handles. Generate verified C++20 headers, Luau `buffer` codecs, and zero-GC, zero-`unsafe` `Span<byte>` C# (`.NET Standard 2.1`) codecs with automatic `ValidatePayload`, `VisitHandles`, and 64-bit FNV-1a `SchemaHash` validation.
- **Single Orchestration Crossing per Frame + Opt-In Sync Numeric Eval**: Dual binary buffers execute an entire frame's script batch in one orchestration `lua_resume` per logic frame (`< 1 KB/frame` steady-state Luau GC allocation). Non-deterministic authoritative worlds can additionally opt into restricted synchronous numeric formula evaluation (`lua_pcall`) inside an isolated read-only formula thread with an AST whitelist and independent safepoint budget (ideal for GAS `ExecutionCalculation` formulas).
- **Universal Entity & Virtual Behavior Orchestration (HFSM & Coroutines)**: Built-in `--!strict` [`@luauflow/hfsm`](./Scripts/LuauFlow/hfsm.luau) and [`@luauflow/scheduler`](./Scripts/LuauFlow/scheduler.luau) with pooled coroutines, monotonic `ActionToken` + `HostEpoch` ghost-event rejection, automatic `CancelAction` on state exit, reserved reliable terminal delivery, and optional 16-byte POD state mirroring ([`@luauflow/presentation`](./Scripts/LuauFlow/presentation.luau))—reusable across players, NPCs, vehicles, ECS units, and logic/ability hosts (in UE, covering `Actor`, `UWorldSubsystem`, GAS `GameplayAbility`, and UE Mass entities).
- **Bit-Exact Determinism & Replay**: Optional deterministic sandbox (AST static guard, 53-bit fixed-point math, per-entity Xoshiro256\*\* PRNG, 1,024-frame FNV-1a hash ring, binary replay & desync dump), verified bit-identical over 10,000 frames across Win64 MSVC and Linux GCC.
- **Standalone C++ / C Embedding & UE Plugin Sync**: Embed directly via CMake or C ABI, or pair with [`LuauFlowUEPlugin`](https://github.com/LuauFlow/LuauFlowUEPlugin) via [`Tools/BuildLuau.py`](./Tools/BuildLuau.py) and [`Tools/SyncToUE.py`](./Tools/SyncToUE.py).

---

## Comparison & Trade-Offs

There is no silver bullet—choose based on your architecture, hot-reload scope, and performance constraints:

| Dimension | LuauFlow | Reflection-Based Lua (UnLua / xLua, etc.) | Engine-Native (UE Blueprint/StateTree, Unity C#/DOTS) |
| --- | --- | --- | --- |
| **Authoring** | `+` Plain-text `--!strict` HFSM + coroutines, clean Git diffs<br>`-` Cross-boundary calls require YAML schemas & executors upfront—less ad-hoc than reflection | `+` Direct access to vast engine APIs out of the box<br>`-` Dynamic typing + implicit reflection coupling raise refactor risk | `+` Deep editor & debugger integration, zero extra framework<br>`-` Binary visual graphs are hard to diff/merge; C++ iteration is slower |
| **Object / ECS Fit** | `+` One script drives both Objects and ECS frameworks (UE Mass, Unity DOTS, custom ECS)<br>`-` High-level orchestration only; projects maintain executors & component/data mappings | `+` Seamless fit for `UObject` / `MonoBehaviour`<br>`-` Tightly coupled to object reflection; hard to integrate with objectless ECS | `+` Richest native ecosystems for both Object and ECS<br>`-` Object and ECS logic are usually siloed into separate codebases |
| **Hot Reload** | `+` Transactional script hot-reload (preserves blackboard; zero mutation on failure) & `.luauc` bytecode updates<br>`-` **Script layer only**: C++ executor bugs or YAML schema changes (`SchemaHash` mismatch) still require a C++ rebuild | `+` Script hot-fixable and can sometimes work around issues via exported APIs<br>`-` Native C++ bugs or unexported APIs still require a rebuild | `+` Smooth in-editor Blueprint / C# iteration<br>`-` Shipping native logic hot-updates face heavy platform & compiler limits |
| **Performance** | `+` One `lua_resume` per frame + batched binary buffer, zero-alloc hot path (CI budget: `< 1 KB/frame` steady state, empty Step P95 `< 0.02 ms`)<br>`-` Async batching introduces **1-frame latency**; unsuitable for tight numeric/physics loops | `+` Low-frequency calls have modest overhead<br>`-` High-frequency per-call crossings trigger reflection lookup & GC churn | `+` Native C++ / Burst offers the highest compute ceiling and zero crossing latency<br>`-` Blueprint VM still carries interpretation overhead |
| **AI-Assisted Dev** | `+` 100% plain text + `--!strict` + narrow YAML contract + headless unit tests<br>`-` Less public training data for Luau than Lua/C#; supply project protocol & framework docs as context | `+` Abundant public training data<br>`-` Dynamic typing + huge reflection surface increase API hallucination | `+` Massive C# / C++ training corpus<br>`-` Binary visual graphs (Blueprints / StateTrees) are hard for AI to read, edit, and diff |

---

## Why Luau Instead of Standard Lua / LuaJIT?

| Dimension | Luau | Standard Lua (5.1–5.4) | LuaJIT |
| --- | --- | --- | --- |
| **Type System** | Built-in gradual typing (`--!strict`) + mature `luau-lsp`, catching typos & type bugs before runtime | Dynamically typed (relies on external annotation tools) | Dynamically typed |
| **Binary Wire & Vectors** | Native `buffer` & value-type `vector`—zero-allocation wire codecs | No native `buffer` / `vector`; requires userdata boxing or C extensions | Relies on FFI `cdata` with platform caveats |
| **Sandbox & Determinism** | Built-in `luaL_sandbox` + exposed `Luau.Ast` for static pre-load checks against non-deterministic APIs | Requires custom sandboxing & external static analysis | Same, plus FFI weakens strict sandboxing |
| **Runtime & Platforms** | Modern cross-platform VM + opt-in Native CodeGen, actively maintained by Roblox (MIT) | Broad portability, lower interpreter throughput | Console / mobile / ARM64 architecture & memory limits; stagnant upstream |
| **Trade-Offs** | **Much smaller third-party library ecosystem than Lua; no LuaJIT FFI**—native capabilities must be bridged explicitly via C API / protocols | Largest ecosystem, trivial to embed | Effortless C interop via FFI |

---

## Quick Start

### 1. Build & Test the Standalone C++20 Core

**Prerequisites**: CMake 3.28+, C++20 compiler (MSVC ABI on Windows, GCC or Clang on Linux), Python 3.10+, plus the .NET 10 SDK and .NET 8 runtime for the full managed test suite.

```powershell
# Clone repository
git clone https://github.com/LuauFlow/LuauFlow
cd LuauFlow

# 1. Verify / regenerate Buffer protocols (C++ / Luau / C#)
python Tools/LuauFlowBufferGen.py --scan Protocols --check

# 2. Build LuauFlow C++20 Core and run headless tests
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure

# 3. (Optional) Run Python generator tests & C# .NET Standard 2.1 wire tests
pytest Tools/tests
dotnet test csharp/LuauFlow.Protocol.Tests
```

### 2. Pair with Unreal Engine (`LuauFlowUEPlugin`)

1. Clone the [LuauFlowUEPlugin](https://github.com/LuauFlow/LuauFlowUEPlugin) repository into `<YourUEProject>/Plugins/`.
2. Build precompiled Luau static libraries and sync Core into `LuauFlowCore`:
   ```powershell
   # Development link (Windows Junction)
   python Tools/BuildLuau.py --output "<YourUEProject>/Plugins/LuauFlowCore/Source/LuauThirdParty/Win64"
   python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore"

   # Or export a self-contained bundle (no junction dependency)
   python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore" --bundle
   ```

For full step-by-step instructions, custom Buffer protocol authoring, and minimal working examples, see the [Getting Started](./UserGuide/en/03-Getting-Started.md) and [Unreal Engine Integration](./UserGuide/en/05-UE-Integration.md).

---

## Install Unity packages

Use the Git entries in [Unity Integration](./UserGuide/en/07-Unity-Integration.md) to install [LuauFlowUnity](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0). Pin all packages to `v0.2.0`. See [Runtime isolation and extensibility](./UserGuide/en/08-Runtime-Isolation-and-Extensibility.md) to run multiple worlds in one session. Keep [Core](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.core) in all profiles and add [Object](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.object) or [Entities](https://github.com/LuauFlow/LuauFlowUnity/tree/v0.2.0/Packages/com.luauflow.entities) as needed. Core supplies native libraries for Win64 and Linux x64, built-in scripts and linker rules. Project scripts start at `Assets/StreamingAssets/LuauFlow/Scripts/Game/main.luau`.

Unity 6000.3.18f1 is the primary Editor. Core and Object also run on 2022.3.14f1. By default UPM resolves the Entities dependency. To reproduce the ECS test baseline, pin `com.unity.entities` to 1.3.14 in the project manifest. Its Editor minimum is 2022.3.20f1. For a standalone source build, run [`python Tools/RunHostTests.py`](./Tools/RunHostTests.py) from a native developer shell.

## User Guide

Browse the **[User Guide Index](./UserGuide/README.md)** or jump directly to a chapter:

| # | Chapter | Topics |
| --- | --- | --- |
| 01 | [Overview](./UserGuide/en/01-Overview.md) | Core concepts, design philosophy, capability summary, and use cases |
| 02 | [Architecture](./UserGuide/en/02-Architecture.md) | Three-layer boundary, module dependency rules, single-frame flow, threading & lifecycle |
| 03 | [Getting Started](./UserGuide/en/03-Getting-Started.md) | Building Core, UE plugin setup, custom Buffer protocols & codegen, minimal Guard patrol setup |
| 04 | [Luau Scripting](./UserGuide/en/04-Luau-Scripting.md) | HFSM, Coroutine Scheduler, Actions, Presentation Mirror, zero-GC practices |
| 05 | [Unreal Engine Integration](./UserGuide/en/05-UE-Integration.md) | `LuauFlowCore`, Virtual `ScriptBinding`, `LuauFlowActor`, GAS (`AbilityTask` / `ApplyEffectToTarget` / `ExecutionCalculation`), `LuauFlowMass`, Actor↔Mass Rebind |
| 06 | [Advanced Topics](./UserGuide/en/06-Advanced-Topics.md) | C/C++ embedding, numeric evaluation, watchdog budgets and load timings, networking & lockstep replay, Editor tooling & mixed `.luauc` packaging |
| 07 | [Unity Integration](./UserGuide/en/07-Unity-Integration.md) | Git UPM installation, Object and ECS examples, mixed hosts, AOT, statistics and lockstep |
| 08 | [Runtime isolation and extensibility](./UserGuide/en/08-Runtime-Isolation-and-Extensibility.md) | Multiple instances, module access, authorization, resource limits and recovery |

---

## License & Attribution

LuauFlow is licensed under the **Apache License, Version 2.0** (free for personal and commercial use). See [`LICENSE`](./LICENSE) and [`NOTICE`](./NOTICE).

In accordance with **Section 4(d) of the Apache License 2.0**, when you distribute a product or derivative work (including commercial games) using LuauFlow, please retain the `NOTICE` file or include the following attribution in your documentation, third-party notices, or in-game Credits / About screen:

```text
This product includes LuauFlow (Copyright 2026 TXH Cat, https://github.com/LuauFlow/LuauFlow),
licensed under the Apache License, Version 2.0.
LuauFlow embeds Luau (MIT License, Copyright (c) Roblox Corporation).
```

---

## Contributing

We welcome [issues and bug reports](https://github.com/LuauFlow/LuauFlow/issues) and [pull requests](https://github.com/LuauFlow/LuauFlow/pulls). Before submitting a PR:

1. Keep this repository strictly engine-agnostic (C++20, no exceptions, no RTTI, zero UE/Unity/Godot headers).
2. Never hand-edit `*.buffer.gen.*` files—edit the source [`*.buffer.yaml`](./Protocols) and run `python Tools/LuauFlowBufferGen.py --scan Protocols --check`.
3. Ensure `ctest`, `pytest Tools/tests`, and `dotnet test csharp/LuauFlow.Protocol.Tests` pass cleanly.
4. All contributions submitted to this repository are licensed under the Apache License, Version 2.0 (Section 5).

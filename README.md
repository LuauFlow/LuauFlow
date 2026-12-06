# LuauFlow

**English** | [简体中文](./README.zh-CN.md)

[![License](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](./LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](./CMakeLists.txt)
[![Luau](https://img.shields.io/badge/Luau-0.748-blueviolet.svg)](./Tools/luau_version.json)
[![Unreal Engine](https://img.shields.io/badge/UE%20Plugin-5.8-313131.svg)](./UserGuide/en/05-UE-Integration.md)
[![.NET Standard](https://img.shields.io/badge/.NET%20Standard-2.1%20Protocol-512BD4.svg)](./csharp/LuauFlow.Protocol)

> **Cross-engine Luau behavior orchestration and scripting integration core powered by binary buffer protocols — featuring a Luau ↔ C++20 batched wire protocol, `--!strict` HFSM/coroutine runtime, deterministic lockstep subsystem, and multi-target code generator.**

LuauFlow combines a **high-performance Luau ↔ C++ binary communication protocol** with a **three-layer behavior architecture** that decouples scripting, host binding, and concrete execution across players, NPCs, vehicles, abilities, Mass crowds, and simulations:

- **Binary Buffer Protocol & Core Runtime (this repository)**: 100% engine-agnostic C++20 runtime (no exceptions, no RTTI) + flat C ABI (`include/luauflow/c_api.h`) + Luau 0.748 VM + multi-target `*.buffer.yaml` (`schema: 1`) code generator (C++ / Luau / C# `.NET Standard 2.1`) + built-in `--!strict` HFSM & coroutine scheduler + optional restricted synchronous numeric formula evaluator + deterministic lockstep subsystem.
- **Unreal Engine Plugin Suite (`LuauFlowUEPlugin`, `https://github.com/LuauFlow/LuauFlowUEPlugin`)**: Modular Unreal Engine 5.8 (compatible with 5.4–5.8) plugins (`LuauFlowCore` with shared Virtual `ULuauFlowScriptBinding`, `LuauFlowActor`, `LuauFlowMass`, plus opt-in extensions `LuauFlowActorGAS` with `UAbilityTask_RunLuauScript` / `ApplyEffectToTarget` / `ULuauFlowGameplayEffectExecutionCalculation`, `LuauFlowMassStandard`, `LuauFlowMassActorBridge`) that bind scripts to Actors, Subsystems, Abilities, or Mass Entities without forcing any movement, animation, or networking stack.
- **Project Layer**: Defines custom game protocols (`0x8000..0xFFFF`), interprets high-level intents (movement, actions, abilities, vehicle controls, interactions) via per-entity executors, and submits immutable completion tickets back to the runtime.

---

## Key Features

- **High-Performance Luau ↔ C++ Binary Buffer Protocol (`schema: 1`)**: Define cross-boundary events (`Inbound`) and intents (`Outbound`) once in `*.buffer.yaml`—supporting fixed POD messages as well as `struct`, `oneof`, bounded `repeated` (`max_count`), strictly-ascending bounded `map<K, V>`, and declarative `required` handles. Generate verified C++20 headers, Luau `buffer` codecs, and zero-GC, zero-`unsafe` `Span<byte>` C# (`.NET Standard 2.1`) codecs with automatic `ValidatePayload`, `VisitHandles`, and 64-bit FNV-1a `SchemaHash` validation.
- **Single Orchestration Crossing per Frame + Opt-In Sync Numeric Eval**: Dual binary buffers execute an entire frame's script batch in one orchestration `lua_resume` per logic frame (`< 1 KB/frame` steady-state Luau GC allocation). Non-deterministic authoritative worlds can additionally opt into restricted synchronous numeric formula evaluation (`lua_pcall`) inside an isolated read-only formula thread with an AST whitelist and independent safepoint budget (ideal for GAS `ExecutionCalculation` formulas).
- **Universal Entity & Virtual Behavior Orchestration (HFSM & Coroutines)**: Built-in `--!strict` `@luauflow/hfsm` and `@luauflow/scheduler` with pooled coroutines, monotonic `ActionToken` + `HostEpoch` ghost-event rejection, automatic `CancelAction` on state exit, reserved reliable terminal delivery, and optional 16-byte POD state mirroring (`@luauflow/presentation`)—reusable across players, NPCs, vehicles, `UWorldSubsystem`s, GAS `GameplayAbility` tasks, and Mass ECS units.
- **Bit-Exact Determinism & Replay**: Optional deterministic sandbox (AST static guard, 53-bit fixed-point math, per-entity Xoshiro256\*\* PRNG, 1,024-frame FNV-1a hash ring, binary replay & desync dump), verified bit-identical over 10,000 frames across Win64 MSVC and Linux GCC.
- **Standalone C++ / C Embedding & UE Plugin Sync**: Embed directly via CMake or C ABI, or pair with `LuauFlowUEPlugin` via `Tools/BuildLuau.py` and `Tools/SyncToUE.py`.

---

## Quick Start

### 1. Build & Test the Standalone C++20 Core

**Prerequisites**: CMake 3.24+, C++20 compiler (MSVC / GCC / Clang), Python 3.10+, and optionally .NET SDK (for C# protocol tests).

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

1. Clone the companion Unreal Engine plugin repository (`https://github.com/LuauFlow/LuauFlowUEPlugin`) into `<YourUEProject>/Plugins/`.
2. Build precompiled Luau static libraries and sync Core into `LuauFlowCore`:
   ```powershell
   # Development link (Windows Junction)
   python Tools/BuildLuau.py --output "<YourUEProject>/Plugins/LuauFlowCore/Source/LuauThirdParty/Win64"
   python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore"

   # Or export a self-contained bundle (no junction dependency)
   python Tools/SyncToUE.py --plugin "<YourUEProject>/Plugins/LuauFlowCore" --bundle
   ```

For full step-by-step instructions, custom Buffer protocol authoring, and minimal working examples, see the **[User Guide](./UserGuide/en/03-Getting-Started.md)**.

---

## User Guide

Browse the **[User Guide Index](./UserGuide/README.md)** or jump directly to a chapter:

| # | Chapter | Topics |
| --- | --- | --- |
| 01 | [Overview](./UserGuide/en/01-Overview.md) | Core concepts, design philosophy, capability summary, and use cases |
| 02 | [Architecture](./UserGuide/en/02-Architecture.md) | Three-layer boundary, module dependency rules, single-frame flow, threading & lifecycle |
| 03 | [Getting Started](./UserGuide/en/03-Getting-Started.md) | Building Core, UE plugin setup, custom Buffer protocols & codegen, minimal Guard patrol setup |
| 04 | [Luau Scripting](./UserGuide/en/04-Luau-Scripting.md) | HFSM, Coroutine Scheduler, Actions, Presentation Mirror, zero-GC practices |
| 05 | [Unreal Engine Integration](./UserGuide/en/05-UE-Integration.md) | `LuauFlowCore`, Virtual `ScriptBinding`, `LuauFlowActor`, GAS (`AbilityTask` / `ApplyEffectToTarget` / `ExecutionCalculation`), `LuauFlowMass`, Actor↔Mass Rebind |
| 06 | [Advanced Topics](./UserGuide/en/06-Advanced-Topics.md) | C/C++ embedding & sync numeric eval, networking & lockstep replay, Editor tooling & mixed `.luauc` packaging |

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

Issues, bug reports, and pull requests are welcome at `https://github.com/LuauFlow/LuauFlow`. Before submitting a PR:

1. Keep this repository strictly engine-agnostic (C++20, no exceptions, no RTTI, zero UE/Unity/Godot headers).
2. Never hand-edit `*.buffer.gen.*` files—edit the source `*.buffer.yaml` and run `python Tools/LuauFlowBufferGen.py --scan Protocols --check`.
3. Ensure `ctest`, `pytest Tools/tests`, and `dotnet test csharp/LuauFlow.Protocol.Tests` pass cleanly.
4. All contributions submitted to this repository are licensed under the Apache License, Version 2.0 (Section 5).

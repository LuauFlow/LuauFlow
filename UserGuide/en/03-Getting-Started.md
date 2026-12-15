# 03 · Getting Started

**English** · [简体中文](../zh-CN/03-Getting-Started.md) · [Contents](../README.md)

Choose a starting point. Git UPM users can [install the Unity packages](06-Unity-Integration.md#install) directly. UE developers can prepare the build tools and follow [UE setup](05-UE-Integration.md#install). Continue here to build Core independently or extend a protocol.

[1 Tools](#requirements) · [2 Build](#build) · [3 Protocols](#protocols) · [4 Checks](#validation)

[5 Hosts](#integration)

<a name="requirements"></a>

## 3.1 Prerequisites

| Tool | Requirement | Purpose |
| --- | --- | --- |
| **C++20 Compiler** | Windows with MSVC ABI, Linux with GCC or Clang | Build `LuauFlow/` Core and UE plugins |
| **CMake** | 3.28+ | Standalone build & testing of `LuauFlow/` Core |
| **Python** | 3.10+ (3.12+ recommended) | Buffer code generator, Luau build script, UE bundling |
| **Unreal Engine** | 5.8.3 | Validated UE plugin environment with a C++ toolchain |
| **.NET** | SDK 10 and runtime 8 | Protocol tests target net10.0, other host tests target net8.0. The SDK libraries target netstandard2.1 |
| **Unity** | 6000.3.18f1 or Core / Object on 2022.3.14f1 | Git UPM users can go directly to [06 · Unity Integration](./06-Unity-Integration.md). Unity Entities 1.3.14 requires 2022.3.20f1 or later |
| **luau-lsp** | 1.70.1 (optional) | Static type checking & autocomplete in VSCode |

<a name="build"></a>

## 3.2 Get the source and build Core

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
dotnet test csharp/LuauFlow.Protocol.Tests -c Release
```

<a name="protocols"></a>

## 3.3 Define and generate Buffer protocols

Start with the [built-in protocols](../../Protocols). When a project needs its own messages, add `*.buffer.yaml` under its `Protocols` directory. Use `dir: in` for events sent to Luau and `dir: out` for intents sent to the host. The [generator](../../Tools/LuauFlowBufferGen.py) writes C++, Luau and optional C# codecs according to `targets`.

The Git UPM packages load built-in schemas. Generating a C# codec alone does not register a message with the native library.

### Message ID Ranges

| Range | Allocation |
| --- | --- |
| `0x0001 .. 0x00FF` | Required [`Core`](../../Protocols/Core.buffer.yaml) orchestration & debug messages (`0x00F0..0x00FF` excluded from deterministic frame hashes) |
| `0x0100 .. 0x0FFF` | Built-in optional protocols: [`CorePresentation`](../../Protocols/CorePresentation.buffer.yaml), [`CoreRealtime`](../../Protocols/CoreRealtime.buffer.yaml), [`CoreDeterminism`](../../Protocols/CoreDeterminism.buffer.yaml) |
| `0x1000 .. 0x3FFF` | Official extension plugin protocols (e.g., [`ActorGAS`](https://github.com/LuauFlow/LuauFlowUEPlugin/blob/main/LuauFlowActorGAS/Protocols/ActorGAS.buffer.yaml)) |
| `0x8000 .. 0xFFFF` | **Reserved for project-specific custom protocols** |

### Authoring a Project Protocol YAML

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
      - { name: TargetEntity, type: handle, required: true }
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
        type: oneof
        branches:
          - { tag: 1, name: Entity, type: handle, required: true }
          - { tag: 2, name: GroundPos, type: vec3 }
      - { name: ExtraTags, type: "repeated name", max_count: 8 }
```

**Supported `schema: 1` type system** (fixed prefix + sequential bounded tail—no TLV/Varint):
- **Scalar & built-in types**: `bool`, `u8`/`u16`/`u32`/`u64`, `i8`/`i16`/`i32`/`i64`, `f32`/`f64`, `vec3`, `fixed` (8-byte little-endian `int64`, `SCALE = 10000`), `name` (32-bit interned `NameId`), and `handle` (64-bit entity handle; optional `required: true` requires a nonzero ID).
- **Composite & bounded container types**: reusable `struct` definitions, tagged `oneof` unions (unused branch tail bytes are zero-padded and validated), bounded `repeated T` (`max_count`), and bounded `map<K, V>` (`max_count`, strictly ascending unique keys on the wire for deterministic validation).

Run from the `LuauFlow` checkout used above. This example assumes a sibling project named `MyGame`.

```powershell
python Tools/LuauFlowBufferGen.py --scan Protocols --scan ../MyGame/Protocols
```

This example imports `Core`. The generator gathers modules from both scan roots. Default outputs under each project root are `include/luauflow/generated`, `Scripts/Generated` and, for the `csharp` target, `csharp/LuauFlow.Protocol/Generated`. UE also offers [generation and validation menus](05-UE-Integration.md#tools).

<a name="validation"></a>

## 3.4 Protocol validation and SchemaHash

In CI, check the committed outputs with the same scan roots. Edit the YAML and regenerate the affected files.

```powershell
python Tools/LuauFlowBufferGen.py --scan Protocols --scan ../MyGame/Protocols --check
```

1. **Use the generated codecs.** Include `MyGame.buffer.gen.hpp` in C++ and match `lf::gen::MyGame::Id::CastSpell`. For fixed messages use `Msg.ReadAs<T>()`. Copy nested fields into aligned locals with `ReadField` first. For extended messages use the generated `ValidatePayload` and View/Writer types. C# views use `readonly ref struct`. `VisitHandles` visits handles in active branches and containers.
2. **Register the same modules.** Register the project schema with the host before Boot and map the generated directory to a script alias. In Luau, load `require("@luauflow-gen/MyGame.buffer.gen")` and use `Schema.register` before loading `@luauflow/boot`. Follow the generated `write_CastSpell` signature including the union branch and tail. Do not open an action wait after a failed write.
3. **Check the fingerprints.** Boot compares each module’s 64-bit FNV-1a `SchemaHash`. On mismatch, check the enabled modules, imports and generated files, then regenerate, rebuild and restart. Custom hosts should also verify the [combined hash](07-Advanced-Topics.md#embedding) before Boot.

<a name="integration"></a>

## 3.5 Choose a host integration

- [Luau scripting](04-Luau-Scripting.md) introduces state machines, action waits and presentation.
- After [UE setup](05-UE-Integration.md#install), connect scripts and Actors with the [guard example](05-UE-Integration.md#actor).
- After [Unity setup](06-Unity-Integration.md#install), try [moving a cube](06-Unity-Integration.md#object) or [batching with Entities](06-Unity-Integration.md#ecs).
- For another engine, start with the [C ABI step example](07-Advanced-Topics.md#embedding).

---

[Previous · Architecture](02-Architecture.md) · [Contents](../README.md) · [Next · Luau Scripting](04-Luau-Scripting.md)

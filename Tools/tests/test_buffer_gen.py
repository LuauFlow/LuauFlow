# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""L1 tests for the Buffer IDL and the checked-in three-language output."""

import os
import subprocess
import sys
from pathlib import Path
from textwrap import dedent

import pytest


TOOLS = Path(__file__).resolve().parents[1]
CORE = TOOLS.parent / "Protocols"
sys.path.insert(0, str(TOOLS))
import LuauFlowBufferGen as gen


GOLDEN_TEXT = {
    "Core": """module=Core
enum=ActionResult:u8:Succeeded=0,Failed=1,Cancelled=2,Interrupted=3
enum=MigrationHandoffPolicy:u8:Cancel=0,ContinueExisting=1,Reemit=2
msg=EntitySpawned:0x0001:in:-:-:prefix=14;min=14;max=14:Script:name,SpawnFlags:u32,Seed:u32,HostEpoch:u16
msg=EntityDespawned:0x0002:in:-:-:prefix=1;min=1;max=1:Reason:u8
msg=HostMigrated:0x0003:in:-:-:prefix=11;min=11;max=11:PrevHost:u8,NewHost:u8,PrevEpoch:u16,NewEpoch:u16,ActiveToken:u32,HandoffPolicy:Core.MigrationHandoffPolicy:u8
msg=ActionDone:0x0010:in:-:-:prefix=7;min=7;max=7:Token:u32,HostEpoch:u16,Result:Core.ActionResult:u8
msg=Perceived:0x0012:in:-:-:prefix=10;min=10;max=10:Other:handle!opt,Sense:u8,Gained:bool
msg=Signal:0x0013:in:-:-:prefix=16;min=16;max=16:Name:name,Param:i32,Other:handle!opt
msg=CancelAction:0x0085:out:host_executor:-:prefix=4;min=4;max=4:Token:u32
msg=RequestDespawn:0x0086:out:host_executor:-:prefix=1;min=1;max=1:Reason:u8
msg=EmitSignal:0x0087:out:host_executor:-:prefix=16;min=16;max=16:Name:name,Param:i32,Other:handle!opt
msg=DebugStateChanged:0x00f0:out:host_executor:-:prefix=12;min=12;max=12:From:name,To:name,Event:name
msg=DebugLog:0x00f1:out:host_executor:-:prefix=13;min=13;max=13:Level:u8,Text:name,Value:fixed
""",
    "CoreRealtime": """module=CoreRealtime
import=Core:A0F1EF27AA1F6C7F
msg=Damaged:0x0101:in:-:-:prefix=16;min=16;max=16:Instigator:handle!opt,Amount:f32,DamageType:name
msg=InputCommand:0x0102:in:-:-:prefix=17;min=17;max=17:Command:name,Axis:vec3,Pressed:bool
msg=MovementEvent:0x0103:in:-:-:prefix=5;min=5;max=5:Kind:u8,Speed:f32
msg=MoveTo:0x0181:out:host_executor:Token:prefix=21;min=21;max=21:Token:u32,Goal:vec3,AcceptRadius:f32,SpeedMode:u8
msg=MoveToEntity:0x0182:out:host_executor:Token:prefix=17;min=17;max=17:Token:u32,GoalEntity:handle!req,AcceptRadius:f32,SpeedMode:u8
msg=StopMove:0x0183:out:host_executor:-:prefix=0;min=0;max=0:
""",
    "CorePresentation": """module=CorePresentation
import=Core:A0F1EF27AA1F6C7F
flags=StateFlags:u32:0=Moving,1=Dead,2=Stunned,3=Interacting
msg=SetSyncedState:0x0280:out:host_executor:-:prefix=16;min=16;max=16:StateFlags:CorePresentation.StateFlags:u32,Stance:u8,ActionId:u8,ActionCounter:u8,Reserved:u8,LookAt:handle!opt
msg=PlayAction:0x0284:out:host_executor:Token:prefix=10;min=10;max=10:Token:u32,Action:name,PlayRateMilli:u16
""",
    "CoreDeterminism": """module=CoreDeterminism
import=Core:A0F1EF27AA1F6C7F
msg=DamagedFixed:0x0f01:in:-:-:prefix=20;min=20;max=20:Instigator:handle!opt,Amount:fixed,DamageType:name
msg=InputCommandFixed:0x0f02:in:-:-:prefix=29;min=29;max=29:Command:name,Axis:fvec3,Pressed:bool
msg=MoveToFixed:0x0f81:out:host_executor:Token:prefix=37;min=37;max=37:Token:u32,Goal:fvec3,AcceptRadius:fixed,SpeedMode:u8
msg=MoveToEntityFixed:0x0f82:out:host_executor:Token:prefix=21;min=21;max=21:Token:u32,GoalEntity:handle!req,AcceptRadius:fixed,SpeedMode:u8
msg=StopMoveFixed:0x0f83:out:host_executor:-:prefix=0;min=0;max=0:
""",
}
GOLDEN_HASH = {
    "Core": 0xA0F1EF27AA1F6C7F,
    "CoreRealtime": 0x57038C36E4FB1825,
    "CorePresentation": 0xAE77DAA3831E6410,
    "CoreDeterminism": 0x48C8C5DB1DB1635C,
}
GOLDEN_LAYOUT = {
    "Core": {
        "EntitySpawned": (14, None), "EntityDespawned": (1, None),
        "HostMigrated": (11, None), "ActionDone": (7, None), "Perceived": (10, None),
        "Signal": (16, None), "CancelAction": (4, None), "RequestDespawn": (1, None),
        "EmitSignal": (16, None), "DebugStateChanged": (12, None), "DebugLog": (13, None),
    },
    "CoreRealtime": {
        "Damaged": (16, None), "InputCommand": (17, None), "MovementEvent": (5, None),
        "MoveTo": (21, 0), "MoveToEntity": (17, 0), "StopMove": (0, None),
    },
    "CorePresentation": {"SetSyncedState": (16, None), "PlayAction": (10, 0)},
    "CoreDeterminism": {
        "DamagedFixed": (20, None), "InputCommandFixed": (29, None),
        "MoveToFixed": (37, 0), "MoveToEntityFixed": (21, 0), "StopMoveFixed": (0, None),
    },
}
PROJECT_SCHEMA = """
    schema: 1
    module: GameSkill
    id_range: [0x8000, 0x80ff]
    deterministic: true
    imports:
      - CorePresentation
      - Core
    targets: [
      cpp, luau, "csharp",
    ]
    output: { csharp_namespace: 'Game.Protocol' }
    extends_flags: CorePresentation.StateFlags
    enums:
      Zeta: { type: u16, values: [First, Second] }
      Alpha:
        type: i8
        values: { Positive: 7, Negative: -2 }
    flags:
      ExtraFlags:
        type: u32
        bits: { Vaulting: 31, Climbing: 4 }
    messages:
    - name: ProjectAction
      id: 0x8001
      dir: out
      async_token_field: Token
      doc: 'Use the project''s "skill" # literal, [1, 2].'
      fields:
        - { name: Mode, type: CorePresentation.StateFlags }
        - { name: Kind, type: u8 }
        - name: Token
          type: u32
        - { name: Goal, type: handle }
        - { name: Charges, type: u8[2] }
    - name: ProjectNotice
      id: 32768
      dir: in
      doc: |
        Reuse the preallocated payload # without a comment.
      fields:
        - { name: Result, type: ActionResult }
        - { name: Points, type: "u16[3]" }  # inline comment
"""
PROJECT_TEXT = """module=GameSkill
import=Core:A0F1EF27AA1F6C7F
import=CorePresentation:AE77DAA3831E6410
enum=Alpha:i8:Negative=-2,Positive=7
flags=ExtraFlags:u32:4=Climbing,31=Vaulting
enum=Zeta:u16:First=0,Second=1
msg=ProjectNotice:0x8000:in:-:-:prefix=7;min=7;max=7:Result:Core.ActionResult:u8,Points:u16[3]
msg=ProjectAction:0x8001:out:range:Token:prefix=19;min=19;max=19:Mode:CorePresentation.StateFlags:u32,Kind:u8,Token:u32,Goal:handle!opt,Charges:u8[2]
"""


def source(root, name, text):
    folder = root / "Protocols"
    folder.mkdir(exist_ok=True)
    path = folder / f"{name}.buffer.yaml"
    path.write_bytes(dedent(text).lstrip().encode("utf-8"))
    return path


def cli(*args):
    return subprocess.run([sys.executable, str(TOOLS / "LuauFlowBufferGen.py"), *map(str, args)],
                          capture_output=True, text=True, encoding="utf-8", check=False)


def project(root, text=PROJECT_SCHEMA):
    return source(root, "GameSkill", text)


def layout(protocol):
    return {item.name: (item.wire_size, None if item.async_token == "-" else item.token_offset)
            for item in protocol.messages}


def test_protocol_full_core_schema():
    modules = gen.load_protocols([CORE])
    assert set(modules) == set(GOLDEN_HASH)
    assert {name: protocol.canonical for name, protocol in modules.items()} == GOLDEN_TEXT
    assert {name: protocol.schema_hash for name, protocol in modules.items()} == GOLDEN_HASH
    assert gen.combined_schema_hash(reversed(list(modules.values()))) == 0x94D51253A553B371
    assert {name: layout(protocol) for name, protocol in modules.items()} == GOLDEN_LAYOUT
    for name, protocol in modules.items():
        assert set(protocol.targets) == set(gen.TARGETS)
        assert protocol.deterministic == (name != "CoreRealtime")
        assert protocol.id_range == gen.CORE_RANGES[name]
        assert protocol.imports == (() if name == "Core" else ("Core",))

    outputs = gen.render_outputs(modules, gen.TARGETS)
    assert len(outputs) == 13
    for path, text in outputs.items():
        assert path.read_bytes() == text.encode("utf-8"), path
        assert "\r" not in text and text.endswith("\n")
    assert cli("--scan", CORE, "--check").returncode == 0


EXTENDED_FIXTURE = TOOLS.parent / "tests/fixtures/Protocols"
EXTENDED_TEXT = """module=ExtendedTypes
import=Core:A0F1EF27AA1F6C7F
struct=FixedRecord:Amount:fixed
struct=Observation:Detail:ExtendedTypes.Pair:struct,Subject:handle!opt
struct=Pair:Code:i16,Result:Core.ActionResult:u8
msg=ExtendedEvent:0x9001:in:-:-:prefix=13;min=17;max=63:Sequence:u32,Choice:oneof<none=1;0:None:none,1:Number:u16,2:Array:u16[2],7:Entity:handle!req>,Items:repeated<ExtendedTypes.Observation:struct;max=2>,Parameters:map<name,fixed;max=2;ascending>
msg=ExtendedContainers:0x9002:in:-:-:prefix=9;min=15;max=65:Pick:oneof<none=0;2:Record:ExtendedTypes.Pair:struct,7:Entity:handle!req>,Positions:repeated<u16[2];max=2>,Subjects:repeated<handle!req;max=2>,Records:map<i16,ExtendedTypes.Observation:struct;max=2;ascending>
msg=LargeEvent:0x9003:in:-:-:prefix=0;min=2;max=22530:Items:repeated<ExtendedTypes.Observation:struct;max=2048>
msg=ExtendedIntent:0x9081:out:host_executor:Token:prefix=13;min=17;max=63:Token:u32,Choice:oneof<none=1;0:None:none,1:Number:u16,2:Array:u16[2],7:Entity:handle!req>,Items:repeated<ExtendedTypes.Observation:struct;max=2>,Parameters:map<name,fixed;max=2;ascending>
msg=FixedArrayIntent:0x9082:out:range:-:prefix=36;min=36;max=36:Amounts:fixed[2],Subjects:handle!opt[2],Codes:u16[2]
msg=StructArrayIntent:0x9083:out:range:-:prefix=16;min=16;max=16:Records:ExtendedTypes.FixedRecord:struct[2]
"""
EXTENDED_HASH = 0xAE846CF3AB11F3D9


def test_extended_schema_and_three_backend_goldens():
    modules = gen.load_protocols([CORE, EXTENDED_FIXTURE])
    extended = modules["ExtendedTypes"]
    assert extended.canonical == EXTENDED_TEXT
    assert extended.schema_hash == EXTENDED_HASH
    assert [(msg.prefix_size, msg.min_size, msg.max_size) for msg in extended.messages] == [
        (13, 17, 63), (9, 15, 65), (0, 2, 22530), (13, 17, 63), (36, 36, 36), (16, 16, 16),
    ]
    assert extended.messages[3].token_offset == 0
    fixture_output = EXTENDED_FIXTURE.parent / "generated"
    outputs = {file: text for file, text in gen.render_outputs(modules, gen.TARGETS).items()
               if file.parent == fixture_output}
    assert {file.name for file in outputs} == {
        "ExtendedTypes.buffer.gen.hpp", "ExtendedTypes.buffer.gen.luau", "ExtendedTypes.buffer.gen.cs",
        "BatchTypes.buffer.gen.hpp", "BatchTypes.buffer.gen.luau", "_manifest.gen.luau",
    }
    for file, generated in outputs.items():
        assert file.read_bytes() == generated.encode("utf-8")


def test_batch_layout_uses_exact_structure_and_constraints():
    modules = gen.load_protocols([CORE, EXTENDED_FIXTURE])
    batch = {m.name: gen.batch_layout(m) for m in modules["BatchTypes"].messages}
    core = {m.name: gen.batch_layout(m) for m in modules["Core"].messages}
    assert batch["RecordIn"] == batch["RecordOut"] != batch["ReorderedOut"]
    assert core["Signal"] == core["EmitSignal"] != batch["RequiredOut"]
    assert batch["AsyncOut"] == ""
    assert gen.batch_layout(modules["ExtendedTypes"].messages[0]) == ""


def test_array_branch_width_and_fixed_pod_validators():
    modules = gen.load_protocols([CORE, EXTENDED_FIXTURE])
    extended = modules["ExtendedTypes"]
    luau = gen.render_luau(extended)
    assert 'Name = "Array", Kind = "array", Offset = 0, Width = 4, Count = 2, Stride = 2' in luau
    for name in ("FixedArrayIntent", "StructArrayIntent"):
        message = next(msg for msg in extended.messages if msg.name == name)
        assert not message.extended and message.validates_payload
        assert f"Validate{name}Payload" in gen.render_cpp(extended, modules)
        assert f"{name}.ValidatePayload" in gen.render_cs(extended, modules)
    core = modules["Core"]
    assert not next(msg for msg in core.messages if msg.name == "EntitySpawned").validates_payload
    assert next(msg for msg in core.messages if msg.name == "DebugLog").validates_payload


@pytest.mark.parametrize(("old", "new", "diagnostic"), [
    ("max_count: 2", "max_count: 0", "max_count"),
    ("max_count: 2", "max_count: 65535", "exceeds 65535"),
    ("        max_count: 2\n", "", "max_count"),
    ("tag: 7", "tag: 1", "duplicate branch"),
    ("tag: 7", "tag: 256", "branch tag"),
    ("name: None, tag: 0", "name: Empty, tag: 0", "explicit None"),
    ("name: None, tag: 0", "name: None, tag: 0, type: u8", "None has no value"),
    ("name: Number, tag: 1, type: u16", "name: Number, tag: 1, type: u16, required: true", "scalar handle"),
    ("type: map<name, fixed>", "type: map<handle, fixed>", "unsupported map key"),
    ("type: map<name, fixed>", "type: map<name, f32>", "deterministic message"),
    ("name: Detail, type: Pair", "name: Detail, type: Observation", "cyclic struct"),
    ("name: Code, type: i16", "name: Code, type: f32", "deterministic struct"),
    ("{ name: Code, type: i16 }", "{ name: Code, type: fvec3 }\n      - { name: CodeX, type: u8 }", "generated field collision"),
    ("{ name: Code, type: i16 }", "{ name: Code, type: u8[2] }\n      - { name: CodeArray, type: u8 }", "generated field collision"),
    ("- { name: Code, type: i16 }", "- { name: Code, type: repeated u8, max_count: 1 }", "nested variable-length"),
    ("name: Sequence, type: u32", "name: TryMeasure, type: u32", "reserved field name"),
    ("name: Sequence, type: u32", "name: MaxWireSize, type: u32", "reserved field name"),
    ("name: Sequence, type: u32", "name: ExtendedEventPrefix, type: u32", "generated prefix type"),
    ("structs:", "structs:\n  ExtendedEventView: { fields: [{ name: Code, type: u8 }] }",
     "duplicate generated symbol ExtendedEventView"),
    ("name: Token, type: u32", "name: Token, type: u32[2]", "scalar u32"),
])
def test_extended_schema_rejects_invalid_layouts(tmp_path, old, new, diagnostic):
    fixture = (EXTENDED_FIXTURE / "ExtendedTypes.buffer.yaml").read_text(encoding="utf-8")
    source(tmp_path, "ExtendedTypes", fixture.replace(old, new))
    result = cli("--scan", CORE, "--scan", tmp_path)
    assert result.returncode == 2 and diagnostic in result.stderr


def test_struct_depth_and_imported_values(tmp_path):
    library = """
    schema: 1
    module: StructLibrary
    id_range: [0xA000, 0xA0FF]
    deterministic: true
    targets: [cpp, luau, csharp]
    structs:
      Leaf: { fields: [{ name: Number, type: u8 }] }
      Second: { fields: [{ name: Child, type: Leaf }] }
      Third: { fields: [{ name: Child, type: Second }] }
      Fourth: { fields: [{ name: Child, type: Third }] }
    messages: []
    """
    client = """
    schema: 1
    module: StructClient
    id_range: [0xA100, 0xA1FF]
    deterministic: true
    targets: [cpp, luau, csharp]
    imports: [StructLibrary]
    messages:
      - name: ImportedValue
        id: 0xA100
        dir: in
        fields: [{ name: Position, type: StructLibrary.Fourth }]
    """
    source(tmp_path, "StructLibrary", library)
    path = source(tmp_path, "StructClient", client)
    module = gen.load_protocols([tmp_path])["StructClient"]
    assert module.messages[0].max_size == 1
    path.write_text(dedent(client).lstrip().replace("messages:", """
structs:
  Fifth: { fields: [{ name: Next, type: StructLibrary.Fourth }] }
messages:"""), encoding="utf-8")
    with pytest.raises(gen.SchemaError, match="maximum struct nesting depth"):
        gen.load_protocols([tmp_path])


@pytest.mark.parametrize(("before", "after"), [
    ("tag: 7", "tag: 8"),
    ("type: 'u16[2]'", "type: 'u16[3]'"),
    ("required: true", "required: false"),
    ("max_count: 2", "max_count: 3"),
    ("map<name, fixed>", "map<u32, fixed>"),
    ("- { name: None, tag: 0 }", ""),
])
def test_extended_schema_hash_changes_with_wire_contract(tmp_path, before, after):
    fixture = (EXTENDED_FIXTURE / "ExtendedTypes.buffer.yaml").read_text(encoding="utf-8")
    source(tmp_path, "ExtendedTypes", fixture.replace(before, after))
    assert gen.load_protocols([CORE, tmp_path])["ExtendedTypes"].schema_hash != EXTENDED_HASH


def test_core_only_generation_and_manifest(tmp_path):
    source(tmp_path, "Core", (CORE / "Core.buffer.yaml").read_text(encoding="utf-8"))
    modules = gen.load_protocols([tmp_path])
    assert list(modules) == ["Core"]
    assert gen.combined_schema_hash(modules.values()) == 0x6F2E702F2FCB0DE4
    outputs = gen.render_outputs(modules, gen.TARGETS)
    assert len(outputs) == 4
    manifest = outputs[tmp_path / "Scripts/Generated/_manifest.gen.luau"]
    assert 'Path = "./Core.buffer.gen"' in manifest
    assert "CorePresentation" not in manifest
    assert "require(" not in manifest


def test_inbound_array_reader_initializes_and_reuses_payload_arrays(tmp_path):
    project(tmp_path)
    skill = gen.load_protocols([tmp_path, CORE])["GameSkill"]
    notice = next(message for message in skill.messages if message.name == "ProjectNotice")
    reader = "\n".join(gen.render_luau_message(notice))
    assert "return Shape.open(M.Meta[M.Id.ProjectNotice], b, o, payloadSize, payload)" in reader
    assert "Shape.newPayload(M.Meta[M.Id.ProjectNotice].Fields)" in reader
    assert "Shape.copy(M.Meta[M.Id.ProjectNotice].Fields, dst, src)" in reader
    assert 'Name = "Points", Kind = "array", Offset = 1, Width = 6, Count = 3, Stride = 2' in gen.render_luau(skill)


def test_project_hash_and_three_backend_metadata(tmp_path):
    path = project(tmp_path)
    modules = gen.load_protocols([tmp_path, CORE])
    skill = modules["GameSkill"]
    assert skill.canonical == PROJECT_TEXT
    assert skill.schema_hash == 0x2817B82C2EE9A0EF
    assert gen.combined_schema_hash(modules.values()) == 0xA9CE839C8724801D
    assert skill.extension_mask == 0x80000010
    assert layout(skill) == {"ProjectNotice": (7, None), "ProjectAction": (19, 5)}

    cpp = gen.render_cpp(skill, modules)
    assert 'offsetof(ProjectAction, Token) == 5' in cpp
    assert 'ProjectAction::Dir, 19, 19, 19, true, 5, lf::DispatchMode::Range' in cpp
    assert '{"CorePresentation", "StateFlags", 0x80000010u}' in cpp
    assert "std::uint16_t Points[3];" in cpp
    assert "::lf::gen::Core::ActionResult Result;" in cpp

    luau = gen.render_luau(skill)
    assert 'HasAsyncToken = true, TokenOffset = 5, DispatchMode = "range"' in luau
    assert 'Target = "CorePresentation.StateFlags", Mask = 0x80000010' in luau
    assert "buffer.writeu32(b, o + 5, token)" in luau
    assert luau.index("if not b then return false end") < luau.index("Wire.commit(w, 19)")

    cs = gen.render_cs(skill, modules)
    assert "namespace Game.Protocol" in cs
    assert ('Id_ProjectAction, global::LuauFlow.Protocol.LfBufferDir.Outbound, 19, 19, 19, true, 5, '
            'global::LuauFlow.Protocol.LfDispatchMode.Range,') in cs
    assert "global::LuauFlow.Protocol.Core.ActionResult Result;" in cs
    assert "public struct ChargesArray" in cs
    assert "unsafe" not in cs

    changed_yaml = path.read_text(encoding="utf-8").replace(
        "dir: out\n", "dir: out\n  dispatch: host_executor\n")
    project(tmp_path, changed_yaml)
    changed = gen.load_protocols([CORE, tmp_path])["GameSkill"]
    assert changed.canonical == PROJECT_TEXT.replace(":out:range:", ":out:host_executor:")
    assert changed.schema_hash == 0xC122C14F7FD222CC
    project(tmp_path, changed_yaml.replace("dispatch: host_executor", "dispatch: range"))
    assert gen.load_protocols([CORE, tmp_path])["GameSkill"].schema_hash == skill.schema_hash


def test_output_selection_check_and_idempotence(tmp_path):
    protocol = """
        schema: 1
        module: GameExample
        id_range: [0x8000, 0x8000]
        deterministic: true
        targets: [cpp, luau, csharp]
        output: { cpp_dir: Generated/Native, luau_dir: Generated/Script }
        messages: [{ name: Ping, id: 0x8000, dir: out }]
    """
    path = source(tmp_path, "GameExample", protocol)
    args = ("--scan", tmp_path, "--scan", path.parent, "--targets", "cpp,luau")
    listing = cli(*args, "--list-ids")
    assert listing.returncode == 0
    assert listing.stdout.strip() == "0x8000 GameExample.Ping out WireSize=0 TokenOffset=-"
    assert not (tmp_path / "Generated").exists()
    assert cli(*args, "--check").returncode == 1
    assert not (tmp_path / "Generated").exists()
    assert cli(*args, "--verbose").returncode == 0
    outputs = sorted((tmp_path / "Generated").rglob("*.gen.*"))
    assert {output.name for output in outputs} == {
        "GameExample.buffer.gen.hpp", "GameExample.buffer.gen.luau", "_manifest.gen.luau",
    }
    assert not (tmp_path / "csharp").exists()
    for output in outputs:
        assert b"\r" not in output.read_bytes()
        os.utime(output, ns=(1_600_000_000_000_000_000, 1_600_000_000_000_000_000))
    mtimes = [output.stat().st_mtime_ns for output in outputs]
    assert cli(*args).returncode == 0
    assert cli(*args, "--check").returncode == 0
    assert [output.stat().st_mtime_ns for output in outputs] == mtimes

    outputs[0].write_bytes(b"stale\n")
    assert cli(*args, "--check").returncode == 1
    assert outputs[0].read_bytes() == b"stale\n"
    assert cli(*args).returncode == 0
    assert cli(*args, "--check").returncode == 0

    source(tmp_path, "GameExample", protocol.replace("[cpp, luau, csharp]", "[luau]"))
    selected = gen.render_outputs(gen.load_protocols([tmp_path]), gen.TARGETS)
    assert len(selected) == 2 and all(path.suffix == ".luau" for path in selected)


def test_control_messages_and_wire_helpers():
    modules = gen.load_protocols([CORE])
    for name, command in (("Core", "CancelAction"), ("CoreRealtime", "StopMove"),
                          ("CoreDeterminism", "StopMoveFixed")):
        protocol = modules[name]
        wire_size = GOLDEN_LAYOUT[name][command][0]
        cpp = gen.render_cpp(protocol, modules)
        assert f"{command}::Dir, {wire_size}, {wire_size}, {wire_size}, false, 0, lf::DispatchMode::HostExecutor" in cpp
        lua = gen.render_luau(protocol)
        assert f'MaxWireSize = {wire_size},\n        HasAsyncToken = false, TokenOffset = 0' in lua
        cs = gen.render_cs(protocol, modules)
        assert (f'Id_{command}, global::LuauFlow.Protocol.LfBufferDir.Outbound, '
                f'{wire_size}, {wire_size}, {wire_size}, false, 0, '
                'global::LuauFlow.Protocol.LfDispatchMode.HostExecutor,') in cs
        if wire_size == 0:
            assert f"sizeof({command}) == 1" in cpp
            assert f"Wire.reserve(w, M.Id.{command}, 0, target)" in lua
            assert "Wire.commit(w, 0)" in lua
        assert "if (payload.Length != WireSize) return false;" in cs
        assert "if (dst.Length < WireSize || !IsValid()) return false;" in cs
    lua = gen.render_luau(modules["CoreRealtime"])
    assert "read_InputCommand(b: buffer, o: number, payloadSize: number," in lua
    assert 'Name = "Axis", Kind = "vec3", Offset = 4, Width = 12' in lua
    assert 'payload["Pressed"] = buffer.readu8(b, o + 16) ~= 0' in lua
    assert 'Shape.readValidated(M.Meta[M.Id.InputCommand], b, o, payload)' in lua
    signal = gen.render_luau(modules["Core"])
    assert 'payload["Other"] = buffer.readu32(b, o + 8) + buffer.readu16(b, o + 12) * 4294967296' in signal
    assert "buffer.writef32(b, o + 4, goal.x)" in lua
    assert "Wire.writeValidatedHandle(b, o + 4, goalEntity)" in lua
    assert 'Name = "Instigator", Kind = "handle", Offset = 0, Width = 8' in lua
    lua = gen.render_luau(modules["CoreDeterminism"])
    assert 'Name = "AxisY", Kind = "fixed", Offset = 12, Width = 8' in lua
    assert "Wire.writeFixed(b, o + 20, goalZ)" in lua
    cs = gen.render_cs(modules["CoreDeterminism"], modules)
    assert "ReadInt64LittleEndian(payload.Slice(8, 8))" in cs
    assert "WriteInt64LittleEndian(dst.Slice(12, 8), this.AcceptRadius.Raw)" in cs
    assert "rawAcceptRadius < -(1L << 53) || rawAcceptRadius > (1L << 53)" in cs


@pytest.mark.parametrize("name", ["Id", "MessageId", "WireSize", "Dir", "Size", "Target",
                                  "class", "namespace", "readonly"] + """
    and break do else end false for function if in local nil not or repeat
    return then true until while
""".split())
def test_reserved_fields_rejected(tmp_path, name):
    project(tmp_path, PROJECT_SCHEMA.replace("name: Charges", f"name: '{name}'"))
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == 2
    assert f"reserved field name: {name!r}" in run.stderr


@pytest.mark.parametrize("keyword", ["elseif", "consteval", "finally"])
@pytest.mark.parametrize("old,new,label", [
    ("name: Charges", "name: '{keyword}'", "field name"),
    ("name: ProjectAction", "name: '{keyword}'", "message name"),
    ("Zeta:", "'{keyword}':", "type name"),
    ("ExtraFlags:", "'{keyword}':", "type name"),
    ("First, Second", "'{keyword}', Second", "enum member"),
    ("Positive: 7", "'{keyword}': 7", "enum member"),
    ("Climbing: 4", "'{keyword}': 4", "flag member"),
])
def test_reserved_keywords_in_all_name_positions(tmp_path, keyword, old, new, label):
    project(tmp_path, PROJECT_SCHEMA.replace(old, new.format(keyword=keyword)))
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == 2
    assert f"reserved {label}: {keyword!r}" in run.stderr


@pytest.mark.parametrize("name,message,current,wrong", [
    ("Core", "EntitySpawned", "in", "out"),
    ("Core", "CancelAction", "out", "in"),
    ("CoreRealtime", "Damaged", "in", "out"),
    ("CoreRealtime", "StopMove", "out", "in"),
    ("CorePresentation", "SetSyncedState", "out", "in"),
    ("CoreDeterminism", "DamagedFixed", "in", "out"),
    ("CoreDeterminism", "StopMoveFixed", "out", "in"),
])
def test_core_direction_subranges(tmp_path, name, message, current, wrong):
    for file in CORE.glob("*.buffer.yaml"):
        text = file.read_text(encoding="utf-8")
        if file.name == f"{name}.buffer.yaml":
            start = text.index(f"- name: {message}\n")
            text = text[:start] + text[start:].replace(f"dir: {current}\n", f"dir: {wrong}\n", 1)
        source(tmp_path, file.name.split(".")[0], text)
    run = cli("--scan", tmp_path, "--check")
    assert run.returncode == 2
    assert f"must have dir {current}" in run.stderr


@pytest.mark.parametrize("field_type", ["f32", "f64", "vec3", "f32[2]"])
def test_deterministic_rejects_float_types(tmp_path, field_type):
    project(tmp_path, PROJECT_SCHEMA.replace("type: handle", f"type: {field_type}"))
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == 2
    assert "deterministic message" in run.stderr


@pytest.mark.parametrize("field_type,exit_code", [("u32", 0), ("f32", 2), ("f64", 2), ("vec3", 2)])
def test_message_deterministic_in_realtime_module(tmp_path, field_type, exit_code):
    schema = PROJECT_SCHEMA.replace("deterministic: true", "deterministic: false")
    schema = schema.replace("dir: out\n", "dir: out\n      deterministic: true\n")
    schema = schema.replace("type: handle", f"type: {field_type}").replace('"u16[3]"', '"f32[3]"')
    project(tmp_path, schema)
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == exit_code
    if exit_code:
        assert f"deterministic message cannot use {field_type} (Goal)" in run.stderr
    else:
        protocol = gen.load_protocols([CORE, tmp_path])["GameSkill"]
        assert protocol.deterministic is False
        assert layout(protocol)["ProjectNotice"] == (13, None)


def test_message_deterministic_false_cannot_override_module(tmp_path):
    schema = PROJECT_SCHEMA.replace("dir: out\n", "dir: out\n      deterministic: false\n")
    project(tmp_path, schema.replace("type: handle", "type: f32"))
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == 2
    assert "deterministic message cannot use f32 (Goal)" in run.stderr


@pytest.mark.parametrize("old,new,diagnostic", [
    ("async_token_field: Token", "async_token_field: Missing", "existing field"),
    ("type: u32\n        - { name: Goal", "type: u16\n        - { name: Goal", "scalar u32"),
    ("type: u32\n        - { name: Goal", "type: u32[1]\n        - { name: Goal", "scalar u32"),
    ("dir: in\n      doc:", "dir: in\n      async_token_field: Result\n      doc:", "outbound only"),
    ("dir: in\n      doc:", "dir: in\n      dispatch: range\n      doc:", "inbound dispatch"),
    ("dir: out\n", "dir: out\n      dispatch: other\n", "invalid outbound dispatch"),
    ("dir: out\n", "dir: out\n      deterministic: 'true'\n", "deterministic must be a boolean"),
    ("dir: out\n", "dir: both\n", "dir must be in or out"),
    ("u8[2]", "u8[]", "invalid fixed-width type"),
    ("u8[2]", "u32[16384]", "payload exceeds 65535"),
    ("0x8001", "0x8100", "id is outside id_range"),
    ("0x8001", "0x8000", "duplicate id"),
    ("name: ProjectNotice", "name: Signal", "duplicate message name"),
    ("cpp, luau, \"csharp\"", "cpp, java", "targets must contain"),
    ("CorePresentation.StateFlags }", "Missing.StateFlags }", "unknown type"),
    ("CorePresentation.StateFlags\n", "CorePresentation.ActionResult\n", "unknown flags target"),
    ("Climbing: 4", "Climbing: 0", "extends_flags bit 0"),
    ("Climbing: 4", "Climbing: 32", "outside the u32 range"),
    ("Climbing: 4", "Climbing: 31", "duplicate bit indices"),
    ("id: 32768", "id: 32768\n      id: 32769", "duplicate key"),
    ("output: { csharp_namespace: 'Game.Protocol' }", "output: { cpp_dir: ../outside }",
     "stay within the project"),
])
def test_invalid_protocols_exit_two(tmp_path, old, new, diagnostic):
    assert old in PROJECT_SCHEMA
    project(tmp_path, PROJECT_SCHEMA.replace(old, new))
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == 2
    assert diagnostic in run.stderr


def test_exact_wire_size_limit(tmp_path):
    source(tmp_path, "GameLimit", """
        schema: 1
        module: GameLimit
        id_range: [0xffff, 0xffff]
        deterministic: true
        targets: [cpp]
        messages:
          - { name: Boundary, id: 0xffff, dir: out, fields: [{ name: Data, type: u8[65535] }] }
    """)
    selected = gen.load_protocols([tmp_path])
    assert layout(selected["GameLimit"]) == {"Boundary": (65535, None)}


def test_extends_flags_conflict_across_scan_roots(tmp_path):
    project(tmp_path)
    other = tmp_path / "Other"
    other.mkdir()
    source(other, "GameOverlap", """
        schema: 1
        module: GameOverlap
        id_range: [0x9000, 0x90ff]
        deterministic: true
        targets: [luau]
        imports: [CorePresentation]
        extends_flags: CorePresentation.StateFlags
        flags: { StateFlags: { type: u32, values: { Running: 4 } } }
        messages: []
    """)
    run = cli("--scan", CORE, "--scan", tmp_path / "Protocols", "--scan", other)
    assert run.returncode == 2
    assert "extends_flags bit 4 for CorePresentation.StateFlags" in run.stderr


def test_import_cycle_and_missing_import(tmp_path):
    def add(name, other):
        source(tmp_path, name, f"""
            schema: 1
            module: {name}
            id_range: [0x9000, 0x90ff]
            deterministic: true
            targets: [luau]
            imports: [{other}]
            messages: []
        """)

    add("GameLeft", "GameRight")
    run = cli("--scan", tmp_path)
    assert run.returncode == 2 and "imports unknown module GameRight" in run.stderr
    add("GameRight", "GameLeft")
    run = cli("--scan", tmp_path)
    assert run.returncode == 2 and "cyclic imports" in run.stderr


def test_ignored_hash_inputs(tmp_path):
    path = project(tmp_path, PROJECT_SCHEMA.replace("dir: in", "dir: in # comment")
                   .replace("'Game.Protocol'", '"Different.Protocol"')
                   .replace('cpp, luau, "csharp"', 'luau, cpp')
                   .replace("Reuse the preallocated payload", "Documentation can change")
                   .replace("0x8001", "32769"))
    path.write_bytes(path.read_bytes().replace(b"\n", b"\r\n"))
    assert gen.load_protocols([CORE, tmp_path])["GameSkill"].schema_hash == 0x2817B82C2EE9A0EF


def test_io_error_exit_three(tmp_path):
    run = cli("--scan", tmp_path / "missing")
    assert run.returncode == 3 and "IO error" in run.stderr


def test_yaml_scalar_and_flow_subset():
    assert gen.YamlSubset(r"""
name: "quoted \u0061: #"
message: 'it''s # literal' # comment
flags: { Moving: 0x00, Offset: -0x01 }
enabled: false
nested: [1, { key: ['a,b', "[c]"] }]
indented:
  [1, 2]
""".lstrip()).parse() == {
        "name": "quoted a: #", "message": "it's # literal",
        "flags": {"Moving": 0, "Offset": -1}, "enabled": False,
        "nested": [1, {"key": ["a,b", "[c]"]}],
        "indented": [1, 2],
    }
    assert gen.YamlSubset('{ schema: 1, module: "Core" }').parse() == {
        "schema": 1, "module": "Core",
    }
    assert gen.YamlSubset("--- { first: &value 1, second: *value }\n...").parse() == {
        "first": 1, "second": 1,
    }
    assert gen.YamlSubset('--- { &field:name "first":"text", second: *field:name }\n...').parse() == {
        "first": "text", "second": "first",
    }


def test_yaml_markers_anchors_and_aliases_in_protocol(tmp_path):
    source(tmp_path, "GameAnchors", """
        --- &document
        schema: 1
        module: GameAnchors
        id_range: [0x8000, 0x80ff]
        deterministic: &policy false
        targets: &backends [
          cpp, luau, csharp,
        ]
        enums:
          FirstKind: &kind
            type: &width u8
            values: [One, Two]
          SecondKind: *kind
        messages: &messages
        - name: FirstMessage
          id: 0x8000
          dir: &inbound in
          deterministic: *policy
          doc: &description |
            The next indented line belongs to the scalar.
            ...
          fields: &fields
            - &first { name: Value, type: *width }
            - &second
              name: Other
              type: *width
        - { name: SecondMessage, id: 0x8001, dir: *inbound, doc: *description, fields: *fields }
        - name: ThirdMessage
          id: 0x8002
          dir: out
          fields: [*first, *second]
        ... # document end
        # trailing comment
    """)
    assert cli("--scan", tmp_path).returncode == 0
    assert cli("--scan", tmp_path, "--check").returncode == 0
    protocol = gen.load_protocols([tmp_path])["GameAnchors"]
    assert protocol.definitions["FirstKind"].values == protocol.definitions["SecondKind"].values
    assert protocol.declaration[1]["doc"].endswith("\n...\n")
    assert layout(protocol) == {"FirstMessage": (2, None), "SecondMessage": (2, None),
                                "ThirdMessage": (2, None)}


@pytest.mark.parametrize("yaml,diagnostic", [
    ("---\nschema: 1\n...\n---\nother: true\n", "trailing data"),
    ("---\nschema: *missing\n...\n", "undefined YAML alias 'missing'"),
])
def test_yaml_invalid_alias_or_trailing_document(tmp_path, yaml, diagnostic):
    source(tmp_path, "GameAnchors", yaml)
    run = cli("--scan", tmp_path)
    assert run.returncode == 2
    assert diagnostic in run.stderr


@pytest.mark.parametrize("name", ["WireSize", "MessageId", "Dir", "TryRead", "TryWrite"])
def test_message_name_cannot_match_its_generated_members(tmp_path, name):
    project(tmp_path, PROJECT_SCHEMA.replace("name: ProjectAction", f"name: {name}"))
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == 2 and "reserved message name" in run.stderr


def test_generator_scope_collisions(tmp_path):
    text = PROJECT_SCHEMA.replace("name: ProjectAction", "name: MessageMeta")
    text = text.replace("name: Kind", "name: W").replace("name: Charges", "name: ArgW")
    project(tmp_path, text)
    modules = gen.load_protocols([CORE, tmp_path])
    protocol = modules["GameSkill"]
    assert "public struct MessageMeta" in gen.render_cs(protocol, modules)
    assert "_argW: number" in gen.render_luau(protocol)
    assert "argW: { number }" in gen.render_luau(protocol)
    project(tmp_path, text.replace("Zeta:", "write_MessageMeta:"))
    run = cli("--scan", CORE, "--scan", tmp_path)
    assert run.returncode == 2 and "Luau function write_MessageMeta conflicts with a type" in run.stderr


@pytest.mark.parametrize("module,field,offset", [
    ("Core", "Script", 0),
    ("CoreDeterminism", "DamageType", 16),
    ("CorePresentation", "Action", 4),
    ("CoreRealtime", "DamageType", 12),
])
def test_csharp_core_name_wire_helpers(module, field, offset):
    modules = gen.load_protocols([CORE])
    cs = gen.render_cs(modules[module], modules)
    assert f"public global::LuauFlow.Protocol.LfNameId {field};" in cs
    assert f"decoded.{field} = global::LuauFlow.Protocol.LfWire.ReadName(payload.Slice({offset}, 4));" in cs
    assert f"LfWire.WriteName(dst.Slice({offset}, 4), this.{field});" in cs
    assert "unsafe" not in cs


def test_csharp_name_array_with_schema_shadowing_field(tmp_path):
    text = PROJECT_SCHEMA.replace("name: Kind", "name: GameSkillSchema")
    text = text.replace("type: u8[2]", "type: name[2]")
    project(tmp_path, text)
    modules = gen.load_protocols([CORE, tmp_path])
    cs = gen.render_cs(modules["GameSkill"], modules)
    assert "public byte GameSkillSchema;" in cs
    assert "MessageId = global::Game.Protocol.GameSkillSchema.Id_ProjectAction;" in cs
    assert "private global::LuauFlow.Protocol.LfNameId _item0;" in cs
    assert "decoded.Charges[index] = global::LuauFlow.Protocol.LfWire.ReadName(payload.Slice(offset, 4));" in cs
    assert "LfWire.WriteName(dst.Slice(offset, 4), this.Charges[index]);" in cs


def test_generated_message_directory_and_handle_visitor(tmp_path):
    project(tmp_path, PROJECT_SCHEMA.replace("ProjectAction", "AddedAction"))
    modules = gen.load_protocols([CORE, tmp_path])
    module = modules["GameSkill"]
    luau = gen.render_luau(module)
    names = luau.split("M.MessageNames = table.freeze({", 1)[1].split("}", 1)[0]
    assert names.split() == ['"ProjectNotice",', '"AddedAction",']
    cs = gen.render_cs(module, modules)
    assert "VisitAddedActionHandles" in cs and "VisitProjectNoticeHandles" not in cs
    assert "true, 5, global::LuauFlow.Protocol.LfDispatchMode.Range, null, VisitAddedActionHandles" in cs
    assert "LfWire.ReadHandle(payload.Slice(9, 8))" in cs
    assert "unsafe" not in cs


def test_generated_directory_name_is_reserved(tmp_path):
    project(tmp_path, PROJECT_SCHEMA.replace("ProjectAction", "MessageNames"))
    with pytest.raises(gen.SchemaError, match="MessageNames"):
        gen.load_protocols([CORE, tmp_path])


def test_map_metadata_excludes_control_nested_and_async():
    modules = gen.load_protocols([CORE, EXTENDED_FIXTURE])
    core = modules["Core"]
    assert [msg.name for msg in core.messages if gen.mappable(core, msg)] == ["Perceived", "Signal", "EmitSignal"]
    batch = modules["BatchTypes"]
    eligible = {msg.name for msg in batch.messages if gen.mappable(batch, msg)}
    assert {"RequiredOut", "ReorderedOut"} <= eligible
    assert not {"RecordIn", "RecordOut", "AsyncOut"} & eligible
    cpp = gen.render_cpp(core, modules)
    assert '{"Other", "handle", 8, 8, false}' in cpp
    script = gen.render_luau(core)
    assert "[M.Id.Signal] = M.read_Signal" in script
    assert "[M.Id.EmitSignal] = M.write_EmitSignal" in script

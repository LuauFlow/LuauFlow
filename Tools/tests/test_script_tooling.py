# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
from pathlib import Path
from types import SimpleNamespace
import hashlib
import json
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import CompileScripts
import SyncToUE


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return path


def test_stage_custom_script_aliases(tmp_path, monkeypatch):
    core = tmp_path / "Core"
    monkeypatch.setattr(CompileScripts, "TOOL_ROOT", core)
    write(core / "Scripts/LuauFlow/core.luau", "return {}")
    write(core / "Scripts/Generated/Core.buffer.gen.luau", "return {}")
    project = write(tmp_path / "Project/Test.uproject", "{}")
    write(project.parent / "Config/DefaultGame.ini", CompileScripts.STAGING_RULE)
    write(project.parent / "Scripts/OldEntry.luau", "return 'default root'")
    entry = write(project.parent / "GameOverride/Entry.luau", "return require('@shared-ai/Patrol/Route')")
    custom = write(tmp_path / "SharedAI/Patrol/Route.luau", "return 42")
    write(tmp_path / "SharedAI/Patrol/Native.d.luau", "declare native: number")
    write(project.parent / ".luaurc", json.dumps({"aliases": {
        "game": "GameOverride",
        "shared-ai": "../SharedAI",
        "second_view": "../SharedAI",
        "missing": "DoesNotExist",
        "file": "Test.uproject",
        "noncanonical.alias": "../SharedAI",
    }}))

    def analyze(lsp, directory, scratch, config, scripts):
        assert config["aliases"]["shared-ai"] == custom.parents[1].as_posix()
        assert set(config["aliases"]) == {"game", "luauflow", "luauflow-gen", "second_view", "shared-ai"}
        assert sorted(relative for path, relative in scripts if path == custom) == [
            "second_view/Patrol/Route.luau", "shared-ai/Patrol/Route.luau",
        ]

    def compile_script(command, **kwargs):
        source = Path(command[command.index("--input") + 1])
        target = Path(command[command.index("--output") + 1])
        target.write_bytes(source.read_bytes())
        return SimpleNamespace(returncode=0, stderr="")

    monkeypatch.setattr(CompileScripts, "analyze", analyze)
    monkeypatch.setattr(CompileScripts.subprocess, "run", compile_script)
    CompileScripts.stage(project, "compiler", "luau-lsp", False, 2, 1)
    staged = project.parent / "Content/LuauFlowBytecode"
    assert sorted(path.relative_to(staged).as_posix() for path in staged.rglob("*.luauc")) == [
        "game/Entry.luauc", "luauflow-gen/Core.buffer.gen.luauc", "luauflow/core.luauc",
        "second_view/Patrol/Route.luauc", "shared-ai/Patrol/Route.luauc",
    ]
    assert (staged / "game/Entry.luauc").read_bytes() == entry.read_bytes()
    assert (staged / "shared-ai/Patrol/Route.luauc").read_bytes() == custom.read_bytes()

    write(custom.parent / "Unreachable..luau", "return false")
    with pytest.raises(ValueError, match="inaccessible through the Runtime VFS"):
        CompileScripts.collect_scripts(project, core / "Scripts")


def test_missing_bundle_compiler_leaves_plugin_intact(tmp_path, monkeypatch, capsys):
    core = tmp_path / "Core"
    plugin = tmp_path / "Plugin"
    monkeypatch.setattr(SyncToUE, "ROOT", core)
    monkeypatch.setattr(sys, "argv", ["SyncToUE.py", "--bundle", "--build-luau", "--plugin-dir", str(plugin)])
    sentinel = write(plugin / "Tools" / SyncToUE.COMPILER_NAME, "previous compiler")
    for source, destination in SyncToUE.SYNC_DIRECTORIES:
        write(core / source / "new.txt", "new")
        write(plugin / destination / "old.txt", "old")

    def unexpected_prebuilt(*args):
        pytest.fail("The compiler preflight must precede any writes, including --build-luau")

    monkeypatch.setattr(SyncToUE, "prepare_prebuilt", unexpected_prebuilt)
    assert SyncToUE.main() == 1
    assert "--bundle requires LuauFlowCompiler" in capsys.readouterr().err
    assert sentinel.read_text(encoding="utf-8") == "previous compiler"
    for _, destination in SyncToUE.SYNC_DIRECTORIES:
        assert sorted(path.name for path in (plugin / destination).iterdir()) == ["old.txt"]


@pytest.mark.parametrize("deterministic", [False, True])
def test_numeric_formula_staging_uses_validating_compiler_and_verifies_digest(tmp_path, monkeypatch, deterministic):
    core = tmp_path / "Core"
    monkeypatch.setattr(CompileScripts, "TOOL_ROOT", core)
    write(core / "Scripts/LuauFlow/core.luau", "return {}")
    write(core / "Scripts/Generated/Core.buffer.gen.luau", "return {}")
    project = write(tmp_path / "Project/Test.uproject", "{}")
    write(project.parent / "Config/DefaultGame.ini", CompileScripts.STAGING_RULE)
    formula = write(project.parent / "Scripts/Damage.luau", "return function(x: number) return math.abs(x) end")
    monkeypatch.setattr(CompileScripts, "analyze", lambda *args: None)
    selected = ["@game/Damage"]

    def compiler(command, **kwargs):
        source = Path(command[command.index("--input") + 1])
        target = Path(command[command.index("--output") + 1])
        numeric = source == formula
        det = deterministic and not numeric
        assert ("--numeric-formula" in command) == numeric
        assert ("--deterministic" in command) == det
        assert ("--virtual-path" in command) == det
        if det:
            assert command[command.index("--virtual-path") + 1] == (
                "@" + target.relative_to(target.parents[1]).with_suffix(".luau").as_posix()
            )
        assert command[command.index("--opt") + 1] == ("0" if numeric or det else "2")
        payload = source.read_bytes()
        target.write_bytes(payload)
        return SimpleNamespace(returncode=0, stderr="", stdout=hashlib.sha256(payload).hexdigest())

    monkeypatch.setattr(CompileScripts.subprocess, "run", compiler)
    CompileScripts.stage(project, "compiler", "luau-lsp", deterministic, 2, 1, selected)
    staged = project.parent / "Content/LuauFlowBytecode"
    manifest = staged / "numeric_verified.manifest"
    expected = f"@game/Damage.luauc\t{hashlib.sha256(formula.read_bytes()).hexdigest()}\n"
    assert manifest.read_text(encoding="utf-8") == expected
    det_manifest = staged / "deterministic_verified.manifest"
    if deterministic:
        expected_det = "".join(
            f"@{relative}\t{hashlib.sha256((staged / relative).read_bytes()).hexdigest()}\n"
            for relative in ("luauflow/core.luauc", "luauflow-gen/Core.buffer.gen.luauc")
        )
        assert det_manifest.read_text(encoding="utf-8") == expected_det
    else:
        assert not det_manifest.exists()

    def invalid_digest(command, **kwargs):
        result = compiler(command, **kwargs)
        result.stdout = "invalid SHA"
        return result

    monkeypatch.setattr(CompileScripts.subprocess, "run", invalid_digest)
    with pytest.raises(ValueError, match="incorrect SHA-256"):
        CompileScripts.stage(project, "compiler", "luau-lsp", deterministic, 2, 1, selected)
    assert manifest.read_text(encoding="utf-8") == expected
    if deterministic:
        assert det_manifest.read_text(encoding="utf-8") == expected_det
    with pytest.raises(ValueError, match="missing"):
        CompileScripts.stage(project, "compiler", "luau-lsp", deterministic, 2, 1, ["@game/Missing.luau"])


def test_mixed_staging_applies_both_ast_validators(tmp_path, monkeypatch):
    compiler = next((path for path in CompileScripts.compiler_candidates(CompileScripts.TOOL_ROOT) if path.is_file()), None)
    if compiler is None:
        pytest.skip("LuauFlowCompiler is required for the mixed staging integration test")

    core = tmp_path / "Core"
    monkeypatch.setattr(CompileScripts, "TOOL_ROOT", core)
    monkeypatch.setattr(CompileScripts, "analyze", lambda *args: None)
    write(core / "Scripts/LuauFlow/core.luau", "return {}")
    write(core / "Scripts/Generated/Core.buffer.gen.luau", "return {}")
    project = write(tmp_path / "Project/Test.uproject", "{}")
    write(project.parent / "Config/DefaultGame.ini", CompileScripts.STAGING_RULE)
    normal_source = "return { version = 1 }"
    formula_source = "return function(x: number): number return x ^ 2 end"
    normal = write(project.parent / "Scripts/Entry.luau", normal_source)
    formula = write(project.parent / "Scripts/Damage.luau", formula_source)

    def stage():
        CompileScripts.stage(project, str(compiler), "luau-lsp", True, 2, 1, ["@game/Damage"])

    stage()
    output = project.parent / "Content/LuauFlowBytecode"
    det = output / "deterministic_verified.manifest"
    numeric = output / "numeric_verified.manifest"
    previous = (det.read_bytes(), numeric.read_bytes())

    write(normal, "return 2 ^ 3")
    with pytest.raises(ValueError, match="Compilation failed for @game/Entry"):
        stage()
    write(normal, normal_source)
    write(formula, "return 42")
    with pytest.raises(ValueError, match="Compilation failed for @game/Damage"):
        stage()
    assert (det.read_bytes(), numeric.read_bytes()) == previous


@pytest.mark.parametrize("link_kind", ["symlink", "hardlink"])
def test_bundle_stages_tools_before_replacing_links(tmp_path, monkeypatch, link_kind):
    core = tmp_path / "Core"
    plugin = tmp_path / "Plugin"
    monkeypatch.setattr(SyncToUE, "ROOT", core)
    monkeypatch.setattr(SyncToUE.subprocess, "run", lambda *args, **kwargs: None)
    tools = plugin / "Tools"
    tools.mkdir(parents=True)
    for name in ("LuauFlowBufferGen.py", "CompileScripts.py", SyncToUE.COMPILER_NAME):
        write(core / "Tools" / name, f"bundled {name}")
        outside = write(tmp_path / "External" / name, f"external {name}")
        link = tools / name
        if link_kind == "symlink":
            try:
                link.symlink_to(outside)
            except OSError as error:
                if getattr(error, "winerror", None) == 1314:
                    pytest.skip("Windows file symlinks require Developer Mode or SeCreateSymbolicLinkPrivilege")
                raise
        else:
            link.hardlink_to(outside)

    SyncToUE.sync_bundle_files(plugin, core / "Tools" / SyncToUE.COMPILER_NAME)
    for link in tools.iterdir():
        assert not link.is_symlink()
        assert link.read_text(encoding="utf-8") == f"bundled {link.name}"
        assert (tmp_path / "External" / link.name).read_text(encoding="utf-8") == f"external {link.name}"
    assert len(list(tools.iterdir())) == 3

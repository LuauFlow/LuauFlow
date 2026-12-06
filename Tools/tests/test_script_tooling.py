# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
from pathlib import Path
from types import SimpleNamespace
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

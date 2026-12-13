import os
from pathlib import Path
import sys
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from sync_hosts import MANIFEST, publish


def test_idempotent_clean_owned_files_only(tmp_path):
    (tmp_path / "game").write_bytes(b"user")
    files = {"nested/agent": b"a", "managed": b"b"}
    assert publish(tmp_path, files, True) == 2
    stamp = (tmp_path / "managed").stat().st_mtime_ns
    assert publish(tmp_path, files, True) == 0
    assert (tmp_path / "managed").stat().st_mtime_ns == stamp
    assert publish(tmp_path, {"managed": b"b"}, True) == 1
    assert not (tmp_path / "nested/agent").exists()
    assert (tmp_path / "game").read_bytes() == b"user"


def test_refuse_edit_on_stale_file(tmp_path):
    publish(tmp_path, {"script": b"before"}, True)
    (tmp_path / "script").write_bytes(b"locally modified")
    with pytest.raises(ValueError):
        publish(tmp_path, {}, True)
    assert (tmp_path / "script").read_bytes() == b"locally modified"


def test_lock_rolls_back_earlier_writes(tmp_path, monkeypatch):
    publish(tmp_path, {"a": b"old", "lib": b"loaded"}, True)
    manifest = (tmp_path / MANIFEST).read_bytes()
    replace = os.replace

    def locked(src, dst):
        if Path(src) == tmp_path / "lib":
            raise PermissionError("editor has loaded the native library")
        replace(src, dst)

    monkeypatch.setattr(os, "replace", locked)
    with pytest.raises(PermissionError):
        publish(tmp_path, {"a": b"new", "created": b"tmp", "lib": b"new"}, True)
    assert not (tmp_path / "created").exists()
    assert (tmp_path / "a").read_bytes() == b"old"
    assert (tmp_path / "lib").read_bytes() == b"loaded"
    assert (tmp_path / MANIFEST).read_bytes() == manifest


def test_parent_escape_is_rejected(tmp_path):
    with pytest.raises(ValueError):
        publish(tmp_path, {"../not-owned": b""}, True)

@pytest.mark.parametrize("managed", [False, True])
def test_preserves_unowned_and_changed_files(tmp_path, managed):
    config = tmp_path / "project.godot"
    if managed:
        publish(tmp_path, {"project.godot": b"adapter"}, True)
    config.write_bytes(b"user")
    with pytest.raises(ValueError):
        publish(tmp_path, {"lib": b"x", "project.godot": b"incoming"}, True)
    assert config.read_bytes() == b"user"
    assert not (tmp_path/"lib").exists()


def test_clean_mode_switch_returns_to_dll(tmp_path):
    source = {"core/Runtime.cs": b"code", "core/lib.asmdef": b"assembly", "entities/package.json": b"ecs"}
    dll = {"core/lib.dll": b"assembly"}
    for outputs in (dll,source,dll):
        publish(tmp_path, outputs, True)
        assert {p.relative_to(tmp_path).as_posix() for p in tmp_path.rglob("*")
                if p.is_file() and p.name != MANIFEST} == set(outputs)


def test_identical_unmanaged_file_is_never_adopted(tmp_path):
    source = tmp_path/"existing"
    source.write_bytes(b"same")
    publish(tmp_path, {"existing": b"same"}, True)
    publish(tmp_path, {}, True)
    assert source.read_bytes() == b"same"

@pytest.mark.parametrize("source", [False, True])
def test_unity_packages_do_not_require_project_assets(tmp_path, monkeypatch, source):
    from types import SimpleNamespace
    import sync_hosts as sync

    def fixture(rel):
        file = tmp_path / rel
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_bytes(b"fixture")

    monkeypatch.setattr(sync, "ROOT", tmp_path)
    monkeypatch.setattr(sync, "WORKSPACE", tmp_path)
    core = "LuauFlowUnity/Packages/com.luauflow.core/"
    for file in ("Editor/Processor.cs", "Editor/Processor.cs.meta", "Linker~/link.xml", "Runtime/Plugins/win-x64.meta",
                 "Runtime/Plugins/linux-x64.meta", "Runtime/Managed/LuauFlow.Protocol.dll.meta",
                 "Runtime/Managed/LuauFlow.Runtime.dll.meta", "Tests~/Test.cs", "Runtime/debug.log"):
        fixture(core + file)
    for file in ("Scripts/LuauFlow/boot.luau", "Scripts/Generated/Core.buffer.gen.luau",
                 "luauflow.dll", "libluauflow.so", "LuauFlowUnity/Packages/com.luauflow.object/Runtime/Managed/LuauFlow.Object.dll.meta"):
        fixture(file)
    for lib in ("Protocol", "Runtime", "Object"):
        prefix = f"csharp/LuauFlow.{lib}/"
        fixture(prefix + "Public.cs")
        fixture(prefix + "obj/Generated.cs")
        fixture(prefix + f"bin/Release/netstandard2.1/LuauFlow.{lib}.dll")
    files = sync.collect("Unity", SimpleNamespace(build=tmp_path, bundle=False, without_entities=True,
                                                 source=source, validation=False))
    assert all(f.startswith("Packages/") and "entities" not in f and "Tests~" not in f for f in files)
    assert all(not f.endswith(".log") and "/obj/" not in f for f in files)
    for item in ("Scripts~/LuauFlow/boot.luau", "Scripts~/Generated/Core.buffer.gen.luau",
                 "Editor/Processor.cs", "Editor/Processor.cs.meta", "Linker~/link.xml"):
        assert "Packages/com.luauflow.core/" + item in files
    assert sum(f.endswith("/Public.cs") for f in files) == (3 if source else 0)
    assert sum(f.endswith(".dll") for f in files) == (1 if source else 4)


def test_git_verification_rejects_mixed_revisions_or_embedded_packages(tmp_path):
    import json
    from RunUnityValidation import git_packages, verify_install
    packages = git_packages("v0.1.0", False)
    path = tmp_path/"Packages"
    path.mkdir()
    entries = {name: dict(version=url, source="git", hash="a"*40) for name, url in packages.items()}

    def check():
        (path/"packages-lock.json").write_text(json.dumps(dict(dependencies=entries)))
        verify_install(tmp_path, "v0.1.0", packages)

    check()
    entries["com.luauflow.core"]["hash"] = "b"*40
    with pytest.raises(RuntimeError):
        check()
    entries["com.luauflow.core"]["hash"] = "a"*40
    (path/"com.luauflow.object").mkdir()
    with pytest.raises(RuntimeError):
        check()
    with pytest.raises(ValueError):
        git_packages("../bad", True)

def test_concurrent_edit_preserved_after_preflight(tmp_path, monkeypatch):
    publish(tmp_path, {"a": b"old", "b": b"old"}, True)
    replace = os.replace

    def edit(src, dst):
        if Path(src) == tmp_path/"b":
            Path(src).write_bytes(b"user")
        replace(src, dst)

    monkeypatch.setattr(os, "replace", edit)
    with pytest.raises(ValueError, match="changed during"):
        publish(tmp_path, {"a": b"updated", "b": b"updated"}, True)
    assert (tmp_path/"a").read_bytes() == b"old"
    assert (tmp_path/"b").read_bytes() == b"user"


def test_rollback_retains_backup_on_second_lock(tmp_path, monkeypatch):
    publish(tmp_path, {"a": b"old", "b": b"old"}, True)
    link = os.link

    def fail(src, dst):
        if Path(dst) == tmp_path/"b":
            raise PermissionError("busy")
        return link(src, dst)

    monkeypatch.setattr(os, "link", fail)
    with pytest.raises(RuntimeError, match="Recover originals"):
        publish(tmp_path, {"a": b"new", "b": b"new"}, True)
    assert (tmp_path/"a").read_bytes() == b"old"
    assert next(tmp_path.glob(".luauflow-sync-*/backup/b")).read_bytes() == b"old"


def test_explicit_sdk_refresh_trusts_only_committed_bytes(tmp_path):
    from sync_hosts import digest
    dll = "Packages/runtime.dll"
    path = tmp_path / dll
    path.parent.mkdir()
    path.write_bytes(b"SDK")
    baseline = {dll: digest(b"SDK")}
    with pytest.raises(ValueError):
        publish(tmp_path, {dll: b"new"}, False)
    assert publish(tmp_path, {dll: b"new"}, False, baseline) == 1
    path.write_bytes(b"local edit")
    with pytest.raises(ValueError):
        publish(tmp_path, {dll: b"next"}, False, baseline)
    assert path.read_bytes() == b"local edit"


def test_validation_never_reuses_existing_project(tmp_path, monkeypatch):
    import RunUnityValidation as validation
    from types import SimpleNamespace
    monkeypatch.setattr(validation.uuid, "uuid4", lambda: SimpleNamespace(hex="a"*32))
    project = tmp_path / "UnityValidation" / ("6000.3.18f1-object-" + "a"*10)
    (project/"Packages").mkdir(parents=True)
    (project/".luauflow-validation").write_text(project.name)
    manifest = project/"Packages/manifest.json"
    manifest.write_text("local edit")
    with pytest.raises(FileExistsError):
        validation.validate(None, "6000.3.18f1", tmp_path, "mono", False, False)
    assert manifest.read_text() == "local edit"


def test_git_verification_checks_requested_commit_and_entities(tmp_path):
    import json
    from RunUnityValidation import git_packages, verify_install
    revision = "a"*40
    packages = git_packages(revision, True)
    path = tmp_path/"Packages"
    path.mkdir()
    entries = {name: dict(version=url, source="git", hash="b"*40) for name, url in packages.items()}
    entries["com.unity.entities"] = dict(version="1.3.14")

    def check():
        (path/"packages-lock.json").write_text(json.dumps(dict(dependencies=entries)))
        verify_install(tmp_path, revision, packages)

    with pytest.raises(RuntimeError, match="revisions"):
        check()
    for name in packages:
        entries[name]["hash"] = revision
    check()
    entries["com.unity.entities"]["version"] = "1.4.0"
    with pytest.raises(RuntimeError, match="Entities version"):
        check()


def test_sdk_baseline_rejects_parent_git_root(tmp_path, monkeypatch):
    import sync_hosts
    monkeypatch.setattr(sync_hosts.subprocess, "check_output", lambda cmd: os.fsencode(tmp_path))
    with pytest.raises(ValueError, match="Git root"):
        sync_hosts.sdk_baseline(tmp_path/"nested", {})

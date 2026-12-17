# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
import json
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import GCEnvironment as env
import GCMatrix as matrix


def test_frozen_scripts_and_tools(tmp_path, monkeypatch):
    source = tmp_path / "source"
    monkeypatch.setattr(env, "ROOT", source)
    for file in (env.BINARY, env.LIBRARY, "Scripts/a.luau", "Protocols/a.yaml",
                 *["Tools/" + item for item in env.FILES]):
        target = source / file
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(file)
    dest = tmp_path / "dest"
    assert env.pack(source, dest) == env.verify(dest)
    with pytest.raises(FileExistsError):
        env.pack(source, dest)
    (dest / "Scripts/a.luau").write_text("substituted")
    with pytest.raises(ValueError):
        env.verify(dest)


def test_cpu_counters():
    assert env.busy((0, 10), (90, 110)) == .1
    with pytest.raises(ValueError):
        env.busy((0, 10), (10, 10))


def test_quiet_window_and_local_wsl(tmp_path):
    machine = dict(defaultScheduling=True, uname=["Linux"], affinity=[0, 1], hypervisor="WSL2")
    bundle = tmp_path / "bundle.json"
    bundle.write_text(json.dumps({"LuauFlowPerf": "hash", "libluauflow.so": "x", "Protocols/a": "x",
                                  "Scripts/a": "x", "Tools/a": "x"}))
    manifest = dict(executableSHA256="hash", bundle=matrix.sha(bundle), endBundle=matrix.sha(bundle),
                    filesystems=["ext2/ext3"]*2, started=200, uname=["Linux"], endEnvironment=machine)
    sig = dict(machine=machine, samples=[[i, i * 95, i * 100] for i in range(61)],
               endUTC=199, quiet=True, conflicts=[], cpuBusy=.05)

    def validate(snapshot, release):
        path = tmp_path / "environment.json"
        path.write_text(json.dumps(snapshot))
        matrix.provenance(tmp_path, dict(release, environmentSHA256=matrix.sha(path)), "linux")

    validate(sig, manifest)
    for bad in (dict(sig, samples=sig["samples"][1:]), dict(sig, conflicts=["ctest"]),
                dict(sig, cpuBusy=0), dict(sig, endUTC=170),
                dict(sig, machine=dict(machine, defaultScheduling=False)),
                dict(sig, samples=[[i, i * 90, i * 100] for i in range(61)], cpuBusy=.1)):
        with pytest.raises(ValueError):
            validate(bad, manifest)
    with pytest.raises(ValueError):
        validate(sig, dict(manifest, filesystems=["ext2/ext3", "9p"]))


@pytest.mark.parametrize("args", [
    'dotnet "C:/project/LuauFlow.Validation.dll"',
    'dotnet.exe UnrealBuildTool.dll LuauFlowUEEditor',
    '"/usr/bin/dotnet" test path/to/luauflow',
])
def test_preflight_managed_entrypoints(args):
    assert env.launcher_conflict("dotnet", args)
    assert not env.launcher_conflict("dotnet", "dotnet unrelated.dll")
    assert env.launcher_conflict("python3", "python3 -B Tools/RunPerformance.py Perf.MapExecution")
    assert not env.launcher_conflict("python", "python -B Tools/RunGCMatrix.py")

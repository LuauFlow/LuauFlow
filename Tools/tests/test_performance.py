# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
import csv
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import RunPerformance as perf


def sample(tmp_path, case, clock=800000, gc=0, detail=False):
    path = tmp_path / (case + ".csv")
    with path.open("w", newline="") as f:
        out = csv.writer(f)
        out.writerow("frame,wall,gc,core0,core1,vm,allocated,assists".split(","))
        for i in range(300):
            out.writerow([i+1, clock, gc if i == 125 else 1, 2, 2, 100000, 0, 0])
    return perf.summarize(path, (case, 10000, 1), 300, detail)


def test_legacy_and_forward_are_separate(tmp_path):
    legacy = sample(tmp_path, "echo")
    assert legacy["historical"] == ["mean"] and not legacy["failures"]
    assert sample(tmp_path, "forward", 1000000)["failures"] == ["mean", "P95"]
    assert sample(tmp_path, "map")["failures"] == ["mean"]


def test_spike_keeps_120_frames_on_either_side(tmp_path):
    result = sample(tmp_path, "pressure", gc=500000)
    assert "GC max" in result["failures"]
    assert result["data"]["assistWall"] is None
    assert len((tmp_path / "pressure.window.csv").read_text().splitlines()) == 242
    assert not sample(tmp_path, "sleep", gc=500000, detail=True)["failures"]


def test_gc_reference_uses_the_same_configuration(tmp_path, monkeypatch):
    reference = tmp_path / "original"
    scripts = reference / "Scripts/LuauFlow"
    scripts.mkdir(parents=True)
    (scripts / "step.luau").touch()
    for folder in (reference, tmp_path):
        (folder / perf.EXE).write_bytes(b"fixture")
    commands = []

    def execute(command, stdout, **kwargs):
        commands.append(command)
        stdout.write("frame,wall,gc,core0,core1,vm,allocated,assists\n")
        stdout.writelines(f"{i},1,1,0,0,1,0,0\n" for i in range(300))
        return perf.subprocess.CompletedProcess(command, 0, stderr="LF_PERF echo 0 50 32 0 64 0\n")

    monkeypatch.setattr(perf.subprocess, "run", execute)
    monkeypatch.setattr(perf.platform, "platform", lambda: "test")
    monkeypatch.setattr(perf.platform, "processor", lambda: "test")
    monkeypatch.setattr(sys, "argv", ["runner", "Perf.MessageBatch", "--mode", "echo", "--rounds", "1",
                                     "--build", str(tmp_path), "--out", str(tmp_path), "--reference", str(reference),
                                     "--watchdog", "50", "--interval", "32"])
    assert perf.main() == 0
    assert [cmd[0] for cmd in commands] == [str(reference / perf.EXE), str(tmp_path / perf.EXE)]
    assert commands[0][6:12] == commands[1][6:12] == ["0", "50", "0", "0", "32", "0"]


def test_multi_splits_per_world_and_rejects_missing_worlds(tmp_path):
    import pytest

    path = tmp_path / "multi.csv"
    sample_world = "frame,wall,gc,core0,core1,vm,allocated,assists\n1,5,1,0,0,100,0,0\n"
    path.write_text(sample_world * 4)
    worlds = list(perf.split_worlds(path, 1))
    assert [case[0] for _, case in worlds] == ["empty", "pressure", "pressure", "pressure"]
    assert [case[3] for _, case in worlds[1:]] == [1024, 8192, 65536]
    assert all(file.read_text() == sample_world for file, _ in worlds)
    truncated = tmp_path / "truncated.csv"
    truncated.write_text(sample_world * 3)
    with pytest.raises(ValueError, match="Missing CSV header"):
        list(perf.split_worlds(truncated, 1))

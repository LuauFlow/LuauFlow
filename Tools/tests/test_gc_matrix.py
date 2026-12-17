# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
import copy
import io
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import GCMatrix as matrix


def test_matrix_has_unique_world_and_round_identities():
    values = [name for suite in matrix.PLAN for run in matrix.schedule(suite) for _, name, _ in run.worlds()]
    assert len(set(values)) == len(values) == 38
    assert sum("world" in name for name in values) == 12


def test_reject_forged_telemetry():
    run = next(matrix.schedule("Perf.GCMulti"))
    i, name, case = list(run.worlds())[1]
    row = dict(command="app multi 0 0 600 36000 0 0 0 0 1 0".split(),
               case=case, workload=case, config=matrix.CONFIG, samples=36000, returncode=0,
               diagnostic=False, csv=name + ".csv", warmup=600, sequence=1, round=1, world=i, executableSHA256="a",
               stderr="LF_PERF multi 0 0 1 0 64 0\nLF_CASE 0 0 600 36000 0\n" +
                      "".join(f"LF_WORLD {j} {k}\n" for j, k in enumerate(matrix.WORLDS)))

    def evaluate(data):
        matrix.identity(data, run, i, name, case, "a", False)

    evaluate(row)
    for key, value in [("round", 2), ("world", 2), ("sequence", 2), ("warmup", 0),
                       ("workload", ["pressure", 0, 0, 8192]), ("executableSHA256", "b"),
                       ("config", dict(matrix.CONFIG, fixed=True)), ("diagnostic", True),
                       ("stderr", row["stderr"].replace("1024", "8192")), ("csv", "other.csv")]:
        with pytest.raises(ValueError):
            evaluate(dict(copy.deepcopy(row), **{key: value}))


def test_paced_runs_need_independent_program_durations():
    for run in matrix.schedule("Perf.Paced"):
        i, name, case = next(run.worlds())
        row = dict(command=["app", run.mode, "0", str(run.entities), "600", "36000", "0", "0",
                            str(run.size), "0", "1", "0"],
                   case=case, config=matrix.CONFIG, samples=36000, returncode=0,
                   diagnostic=False, csv=name + ".csv", warmup=600, sequence=run.order, round=1,
                   startedNs=1, finishedNs=matrix.TEN_MINUTES + 200000, executableSHA256="x",
                   stderr=f"LF_PERF {run.mode} 0 0 1 0 64 0\nLF_CASE 0 {run.entities} 600 36000 {run.size}\n")
        for delta in (0, -1):
            args = dict(row, stderr=row["stderr"] + f"LF_PACED_NS {matrix.TEN_MINUTES + delta}\n")
            if delta:
                with pytest.raises(ValueError, match="paced duration"):
                    matrix.identity(args, run, i, name, case, "x", False)
            else:
                matrix.identity(args, run, i, name, case, "x", False)
    stamps = [i * 10**9 // 60 for i in range(36000)]
    matrix.pace(stamps)
    for j in range(800, 1800):
        stamps[j] += 50000000
    with pytest.raises(ValueError, match="cadence"):
        matrix.pace(stamps)


def test_scan_separates_cpu_units_and_checks_raw_world(tmp_path, monkeypatch):
    monkeypatch.setattr(matrix, "SAMPLES", 4)
    run = next(matrix.schedule("Perf.GCMulti"))
    world, _, case = list(run.worlds())[1]
    file = tmp_path / "sample.csv"
    text = ("frame,stamp,wall,cpu,submit,begin,verifyEnd,gc,vm,allocated,core0,core1,x\n" +
            "".join(f"{602+i},{3999000+i*5000000},600000,10,0,0,600000,500000,10,1096,1,2,0\n" for i in range(4)))
    file.write_bytes(text.encode())
    for platform in ("windows", "linux"):
        _, failures, counts, alerts, _, _ = matrix.scan(file, run, world, case, platform, io.BytesIO(text.encode()))
        assert "GC max" in failures and counts["gc500us"] == 4
        assert counts["cpuGap500us"] == (4 if platform == "linux" else 0)
        assert len(alerts) == 4
    with pytest.raises(ValueError, match="original"):
        matrix.scan(file, run, world, case, "linux", io.BytesIO(text.replace("602,", "603,").encode()))
    file.write_bytes(text.replace("8999000", "3999000").encode())
    with pytest.raises(ValueError, match="stamp"):
        matrix.scan(file, run, world, case, "linux")


@pytest.mark.parametrize("mode", ["pressure", "pacealloc", "burst"])
def test_require_actual_pressure(mode):
    case = [mode, 0, 0, 1024]
    matrix.verify_allocation(case, 602, 1096)
    for size in (0, 8264):
        with pytest.raises(ValueError, match="allocation"):
            matrix.verify_allocation(case, 602, size)
    if mode == "burst":
        matrix.verify_allocation(case, 660, 0)
        with pytest.raises(ValueError, match="unexpected burst"):
            matrix.verify_allocation(case, 660, 1096)

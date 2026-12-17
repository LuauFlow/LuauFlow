# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
import json
from pathlib import Path
import sys

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import GCMatrix as matrix
import GCRelease as gate


def test_release_bounds_and_no_round_splicing():
    previous = {"p99": 1000, "vm": 2000}
    assert not gate.regressions(previous, dict(p99=1050, vm=2100))
    assert gate.regressions(previous, dict(p99=1051, vm=2101)) == ["p99", "vm"]
    assert gate.messages(dict(mean=799999, p95=999999, failures=[]))
    assert not gate.messages(dict(mean=800000, p95=999999, failures=[]))
    assert not gate.messages(dict(mean=799999, p95=1000000, failures=[]))
    windows = dict(tools={"a": "1"}, matrix=dict(passed=38, peakGC=499999), companions=dict(start=1, end=10), started=22, finished=25, failures=[])
    linux = dict(windows, companions=dict(start=11, end=20), started=26, finished=29)
    assert gate.combined(dict(windows=windows, linux=linux))
    for invalid in (dict(linux, failures=["vm"]), dict(linux, matrix=dict(passed=37, peakGC=10)),
                    dict(linux, matrix=dict(passed=38, peakGC=500000))):
        assert not gate.combined(dict(windows=windows, linux=invalid))
    for bad in (dict(linux, started=24), dict(linux, tools={}), dict(linux, companions=dict(start=9, end=11))):
        with pytest.raises(ValueError):
            gate.combined(dict(windows=windows, linux=bad))


def test_release_csv_refuses_diagnostic_columns_and_peak_regression(tmp_path, monkeypatch):
    monkeypatch.setattr(matrix, "SAMPLES", 4)
    run = next(matrix.schedule("Perf.GCMulti"))
    world, _, case = next(run.worlds())
    file = tmp_path / "x.csv"
    text = ("frame,stamp,wall,cpu,submit,begin,verifyEnd,gc,vm,allocated,core0,core1,gcTid,gcCore0,gcCore1,peakVM\n"
            + "".join(f"{602+i},{1+i*2000},1900,800,0,0,1900,1100,100,0,0,1,0,-1,-1,{105+i}\n" for i in range(4)))
    file.write_text(text)
    result = matrix.scan(file, run, world, case, "windows", release=True)[0]
    assert result["peakVM"] == 108 and result["executed99"] == 1100
    for bad in (text.replace(",0,-1,-1,", ",32,-1,-1,"), text.replace(",108\n", ",105\n")):
        file.write_text(bad)
        with pytest.raises(ValueError):
            matrix.scan(file, run, world, case, "windows", release=True)


def test_companion_requires_observed_assist_counts(tmp_path, monkeypatch):
    monkeypatch.setattr(gate, "SAMPLES", 4)
    report = tmp_path / "d.json"
    case = ["pressure", 0, 0, 1024]
    data = dict(returncode=0, round=1, case=case, warmup=600, samples=4, diagnostic=True, sequence=1,
                executableSHA256="abc", config=dict(matrix.CONFIG, diagnostic=True),
                command="/f/LuauFlowPerf pressure 0 0 600 4 0 0 1024 1 1 0 /f/Scripts".split(),
                stderr="LF_PERF pressure 0 0 1 0 64 1\nLF_CASE 0 0 600 4 1024\n",
                csv="d.csv", startedNs=0, finishedNs=9000, failures=[])
    report.write_text(json.dumps(data))
    path = tmp_path / "d.csv"
    raw = ("frame,stamp,wall,vm,allocated,heap,peakVM,assists,safepoints,assistPause,assistMark,assistRemark,"
           "assistAtomic,assistSweep\n" +
           "".join(f"{602+i},{1+i*2000},1000,100,1096,90,140,2,5,0,100,200,0,0\n" for i in range(4)))
    path.write_text(raw)
    assert gate.sample(report, case, True, 0, "abc", 1, 1, "/f")["assistNs"] == 1200
    for error in (dict(data, startedNs=60), dict(data, finishedNs=5999),
                  dict(data, stderr=data["stderr"].replace("LF_CASE 0", "LF_CASE 100")),
                  dict(data, command=data["command"][:-1] + ["/other/Scripts"])):
        report.write_text(json.dumps(error))
        with pytest.raises(ValueError):
            gate.sample(report, case, True, 0, "abc", 1, 1, "/f")
    report.write_text(json.dumps(data))
    path.write_text(raw.replace(",90,", ",0,"))
    with pytest.raises(ValueError):
        gate.sample(report, case, True, 0, "abc", 1, 1, "/f")

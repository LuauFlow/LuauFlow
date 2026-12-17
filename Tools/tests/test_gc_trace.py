# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
import sys
import json
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import AnalyzeGCTrace as analyze
import CaptureGCTrace as capture
import CorrelateGC as host


def test_namespace_switch_irq_and_run_queue():
    def line(t, task, body):
        return f"   comm-{task}  [012] d..2.  1.{t:06}: {body}"
    raw = [
        line(10, 1, "sched_switch: prev_pid=1 prev_prio=1 prev_state=S ==> next_comm=lfabc next_pid=8"),
        line(25, 8, "softirq_entry: vec=1 [action=TIMER]"),
        line(28, 8, "softirq_exit: vec=1 [action=TIMER]"),
        line(32, 8, "sched_switch: prev_pid=8 prev_prio=120 prev_state=R+ ==> next_comm=task next_pid=2"),
        line(100, 2, "sched_migrate_task: comm=lf pid=8 orig_cpu=2 dest_cpu=8"),
        line(115, 3, "sched_switch: prev_pid=3 prev_prio=120 prev_state=S ==> next_comm=lf next_pid=8"),
    ]
    row = dict(gcStart=1000020000, gcEnd=1000120000, gc=99000)
    events = analyze.parse_events(raw, 8, "lfabc")
    result = analyze.classify(row, events, True, True)
    assert result["offCpuNs"] == result["runnableNs"] == 83000
    assert result["interruptNs"] == 3000 and result["evidence"] == "runnable-wait"
    assert [e[1] for e in result["events"]] == ["sched_migrate_task"]
    assert analyze.classify(row, events, True, False)["evidence"] == "insufficient"
    assert analyze.classify(row | {"gc": 30000}, events, True, True)["evidence"] == "insufficient"
    with pytest.raises(ValueError):
        analyze.parse_events(raw, 8, "wrong")
    with pytest.raises(ValueError):
        analyze.parse_events(raw[:-1], 8, "lfabc")


def test_wakeup_bounds_and_union():
    events = ([(0, 120000, "S", "x", 80000)], [(0, 100000, "irq")], [])
    report = analyze.classify(dict(stamp=0, wall=130000), events, False, True)
    assert report["offCpuNs"] == 119000 and report["runnableNs"] == 40000
    assert report["interruptNs"] == 0 and report["evidence"] == "off-cpu"


def test_sync_uncertainty_and_bracket():
    def sample(phase, t, spread):
        return [phase, t + 300000 - spread, t, t + 100, t + 300100 + spread]

    points = [sample(p, t * 10**6, 20000) for t, p in enumerate(("before", "during", "after"), 1)]
    assert not capture.alignment(points[:2])["precise"]
    assert not capture.alignment([p[:1] + [0, 0, 100, 1] for p in points])["precise"]
    poor = [sample("during", 2000000, 50001), points[0], points[-1]]
    assert not capture.alignment(poor)["precise"]
    sync = json.loads(json.dumps(capture.alignment(poor + points)))
    guest = {"exchanges": poor + points, "kernel": {"start": 1, "end": 4000000}}
    bounds = dict(winEnd=1, end=4000000, frequency=10**9)
    assert sync["precise"] and sync["errorNs"] == 20000
    assert host.host_window(guest, sync, bounds, 0)["quality"] == "aligned"
    assert host.host_window(guest, sync, bounds | dict(end=2000000), 0)["quality"] == "different-session"


def test_etw_tid_and_loss(tmp_path):
    path = tmp_path / "trace.csv"
    path.write_text("T-Start,1,LuauFlowPerf.exe (12),30\nCSwitch,3,x,5,0,0,0,0,y,30\n"
                    "CSwitch,20,x,30,0,0,0,0,y,5\nT-End,24,LuauFlowPerf.exe (12),30\n")
    assert host.load_events(path, "30") == ([(3, 20)], [], [], 1, 24)
    with pytest.raises(ValueError):
        host.load_events(path, "5")
    (tmp_path / "stats.log").write_text("Total # Lost Buffers : 0\nTotal # Lost Events : 1\n")
    with pytest.raises(ValueError):
        host.metadata(tmp_path)


def test_distinct_gc_and_step_evidence():
    row = dict(gcStart=200000, gcEnd=320000, gc=119500, stamp=0, wall=1200000)
    assert list(analyze.intervals(row, False, 700000)) == ["gc", "step"]
    events = ([(400000, 1140000, "R", "worker", None)], [], [])
    assert analyze.classify(row, events, True, True)["offCpuNs"] == 0
    assert analyze.classify(row, events, False, True)["runnableNs"] == 740000

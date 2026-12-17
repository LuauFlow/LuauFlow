# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
import io
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import RunGCDiagnostics as diag


def test_same_core_wait_and_missing_counters(monkeypatch):
    monkeypatch.setattr(sys, "platform", "linux")
    data = ("stamp,wall,readCost,core0,core1,kind,voluntary,involuntary,minor,major,threadNs,rawDelta\n"
            "1,1500000,82,2,2,0,0,1,-1,-1,30000,1500150\n")
    ((header, rows),) = diag.batches(io.StringIO(data))
    result = diag.summary(header, rows, "light", 0, "control", 1, 123)
    assert result["coreChanges"] == 0 and result["involuntary"] == 1
    assert result["minor"] is None and result["cpuGap500"] == 1
    monkeypatch.setattr(sys, "platform", "win32")
    assert "cpuGap500" not in diag.summary(header, rows, "light", 0, "control", 1, 123)


def test_per_world_gather_rejects_wrong_thread_and_probe():
    header = "frame world runtimeId gcTid gcSegments gcStart gcEnd post wall core0 core1 assistPause assistMark assistRemark assistAtomic assistSweep".split()
    data = [[602, 1, 999, 33, 1, 1, 12, 0, 15, 1, 2] + [0]*5]
    assert diag.summary(header, data, "light", 1, "multi", 1, 33)["runtime"] == 999
    for level, world, tid in (("light", 2, 33), ("light", 1, 34), ("detail", 1, 33)):
        with pytest.raises(ValueError):
            diag.summary(header, data, level, world, "multi", 1, tid)


def test_truncated_probe():
    with pytest.raises(ValueError, match="column count"):
        list(diag.batches(io.StringIO("frame,world\n1\n")))


def test_gc_cpu_counters_share_executed_denominator():
    header = "frame world runtimeId gcTid gcSegments gcStart gcEnd post wall core0 core1".split()
    header.extend("gcCpu gcThreadNs assistPause assistMark assistRemark assistAtomic assistSweep".split())
    data = [[602, 0, 11, 0, 0, 0, 0, 0, 15, 1, 1, 0, -1] + [0]*5,
            [603, 0, 11, 33, 1, 30, 42, 0, 15, 1, 1, 123, 456] + [0]*5]
    result = diag.summary(header, data, "light", 0, "empty", 2, 33)
    assert result["gcCpu"]["n"] == result["gcThreadNs"]["n"] == 1
    assert result["gcCpu"]["mean"] == 123 and result["gcThreadNs"]["mean"] == 456

# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Diagnostic workloads. These records are never consumed as release candidates."""
import argparse
import csv
import json
from pathlib import Path
import platform
import statistics
import subprocess
import sys
import time
import uuid

from GCMatrix import check, percentile, sha
from RunPerformance import EXE, ROOT

SUITES = {
    "Perf.ClockCalibration": ("calibrate", "selftest"),
    "Perf.SchedulerControl": ("control",),
    "Perf.GCThreadAccounting": ("empty", "pressure", "active"),
    "Perf.GCMultiAttribution": ("multi",),
    "Perf.GCPhaseCorrelation": ("pressure", "active", "multi"),
    "Perf.GCProbeOverhead": ("empty", "pressure", "multi", "active"),
}
CONTROL = ("calibrate", "selftest", "control")
LEVELS = {"plain": 0, "light": 2, "detail": 1}


def batches(stream):
    reader = csv.reader(stream)
    header = None
    for values in reader:
        if values[0] in ("stamp", "frame"):
            if header:
                yield header, rows
            header, rows = values, []
        else:
            check(header and len(header) == len(values), "column count")
            rows.append(list(map(int, values)))
    if header:
        yield header, rows


def summary(header, rows, level, world, mode, frames, tid):
    index = {k: i for i, k in enumerate(header)}

    def col(key):
        n = index[key]
        return [r[n] for r in rows]

    check(rows, "empty sample")
    control = mode in CONTROL
    if not control:
        check(col("frame") == list(range(602, 602 + frames)), "missing frames")
        if level != "plain":
            check(set(col("world")) == {world} and len(set(col("runtimeId"))) == 1, "world identity")
            check(all(not t or t == tid for t in col("gcTid")), "thread identity")
            check(all(bool(t) == bool(s) for t, s in zip(col("gcTid"), col("gcSegments"))), "missing GC stamp")
            check(all(t >= g for t, g in zip(col("gcEnd"), col("gcStart"))), "reversed interval")
            check((max(col("post")) > 0) == (level == "detail"), "unexpected script instrumentation")
    result = {"world": world, "retained": len(rows)}
    for key in ("wall", "readCost", "gc", "vm", "peakVM", "steps", "assists", "gcCpu", "gcThreadNs", "mark",
                "atomic", "sweep", "gcBudgetKB"):
        if key not in index or level == "plain" and key not in ("wall", "gc", "vm", "peakVM"):
            continue
        samples = col(key)
        if key in ("gcCpu", "gcThreadNs"):
            samples = [v for v, n in zip(samples, col("gcSegments")) if n]
        values = [v for v in samples if v >= 0]
        result[key] = (dict(n=len(values), mean=statistics.mean(values), median=statistics.median(values),
                            p99=percentile(values, 99), maximum=max(values)) if values else None)
    result["coreChanges"] = sum(a != b for a, b in zip(col("core0"), col("core1")))
    for key in ("voluntary", "involuntary", "minor", "major", "gcVoluntary", "gcInvoluntary", "gcMinor", "gcMajor"):
        if key in index:
            values = [x for x in col(key) if x >= 0]
            result[key] = sum(values) if values else None
    if mode == "selftest":
        check(set(col("kind")) == {1, 2, 3}, "selftest controls")
        check(max(col("wall")) >= 1_000_000, "wait not observed")
        if sys.platform.startswith("linux"):
            check(result["voluntary"] > 0, "missing voluntary switch")
    if not control and level != "plain":
        result["runtime"] = col("runtimeId")[0]
        result["assistNs"] = sum(sum(col("assist" + name)) for name in ("Pause", "Mark", "Remark", "Atomic", "Sweep"))
    if sys.platform.startswith("linux") and "threadNs" in index:
        result["cpuGap500"] = sum(x - y >= 500000 for x, y in zip(col("wall"), col("threadNs")) if y >= 0)
    return result


def linux_pressure():
    if not sys.platform.startswith("linux"):
        return None
    # The child has not started or has already exited. Never attribute
    # /proc/self/schedstat from this Python process to the measured thread.
    info = {"probeThreadSchedstat": None}
    for key in ("pressure/cpu", "sys/kernel/sched_schedstats"):
        try:
            info[key] = (Path("/proc") / key).read_text().strip()
        except OSError:
            info[key] = None
    return info


def execute(exe, output, mode, level, frames, seconds, number, scripts=None):
    control = mode in CONTROL
    n = (seconds if mode == "control" else 1) if control else frames
    cmd = [exe, mode, 0, 2000 if mode == "active" else 0, 600, n, 0, 0, 1024 if mode == "pressure" else 0,
           LEVELS[level], 1, 0]
    if scripts and not control:
        cmd.append(scripts)
    directory = output / f"{mode}-{level}-{number}"
    directory.mkdir(parents=True)
    path = directory / "frames.csv"
    args = list(map(str, cmd))
    record = dict(id=uuid.uuid4().hex, mode=mode, level=level, diagnostic=True, command=args,
                  sha256=sha(exe), system=platform.platform(), before=linux_pressure())
    start = time.monotonic_ns()
    with path.open("xb") as stream:
        result = subprocess.run(args, stdout=stream, stderr=subprocess.PIPE, check=False, text=True)
    record.update(elapsedNs=time.monotonic_ns() - start, code=result.returncode, stderr=result.stderr, after=linux_pressure())
    (directory / "process.json").write_text(json.dumps(record, indent=2), encoding="utf8")
    check(result.returncode == 0, result.stderr)
    lines = result.stderr.splitlines()
    tid = None
    if control or level != "plain":
        line = next(x for x in lines if x.startswith("LF_CLOCK "))
        _, source, frequency, unit, pid, tid = line.split()
        tid = int(tid)
        record.update(clock=source, frequency=int(frequency), cpuUnit=unit, pid=int(pid), tid=tid)
    if control:
        metrics = next(x for x in lines if x.startswith("LF_CONTROL ")).split()[1:]
        counts = dict(zip(("n", "elapsed", "peak", "slow", "readNs", "dropped", "checksum"), map(int, metrics)))
        check(counts["elapsed"] >= n * 10**9 and not counts["dropped"], "control duration or overflow")
        record["control"] = counts
    else:
        check(f"LF_PERF {mode} 0 0 1 0 64 {LEVELS[level]}" in lines, "incorrect probe mode")
    with path.open() as stream:
        worlds = [summary(h, r, level, i, mode, n, tid) for i, (h, r) in enumerate(batches(stream))]
    check(len(worlds) == (4 if mode == "multi" else 1), "world count")
    if mode == "multi" and level != "plain":
        check(len({w["runtime"] for w in worlds}) == 4, "duplicate runtimes")
    record["worlds"] = worlds
    (directory / "summary.json").write_text(json.dumps(record, indent=2), encoding="utf8")
    print(directory.name, "worlds", len(worlds), "seconds", round(record["elapsedNs"] / 1e9, 2), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("suite", choices=SUITES)
    parser.add_argument("--build", type=Path, default=ROOT / "build")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--frames", type=int, default=36000)
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--mode", choices=sorted({m for modes in SUITES.values() for m in modes}))
    parser.add_argument("--scripts", type=Path)
    args = parser.parse_args()
    modes = SUITES[args.suite]
    if args.mode and args.mode not in modes or min(args.frames, args.rounds, args.seconds) < 1:
        parser.error("Unknown workload or invalid duration")
    levels = ["plain", "light", "detail"] if args.suite == "Perf.GCProbeOverhead" else [
        "detail" if args.suite == "Perf.GCPhaseCorrelation" else "light"]
    for k in range(args.rounds):
        for mode in ([args.mode] if args.mode else modes):
            for level in levels[k % len(levels):] + levels[:k % len(levels)]:
                execute(args.build.resolve() / EXE, args.out, mode, level, args.frames, args.seconds, k + 1, args.scripts)


if __name__ == "__main__":
    main()

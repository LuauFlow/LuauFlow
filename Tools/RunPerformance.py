# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Run serial Release measurements. Exit 1 for test errors and 2 for missed budgets."""
import argparse
import csv
import json
import math
import platform
import statistics
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EXE = "LuauFlowPerf" + (".exe" if sys.platform == "win32" else "")
CASES = {
    "Perf.MessageBatch": [(s, 10000, 1) for s in ("echo", "view", "forward")],
    "Perf.MessagePipeline": [("echo", 10000, 1), ("noop", 10000, 1), ("unbound", 10000, 1)],
    "Perf.MessageScaling": [("echo", k, e) for k in (100, 1000, 5000, 10000) for e in (1, 100)],
    "Perf.WatchdogOverhead": [(s, 10000, 1) for s in ("echo", "callback", "budget", "watchdog")],
    "Perf.EmptyStep": [("empty", 0, 0), ("sleep", 0, 100), ("sleep", 0, 2000)],
    "Perf.GCPressure": [("pressure", 0, 0, k) for k in (1024, 8192, 65536)] +
                       [("burst", 0, 0, 65536), ("active", 0, 2000)],
    "Perf.GCLatency": [("sleep", 0, 100)],
    "Perf.Paced": [("pace", 0, 100)],
}


def distribution(values):
    seq = sorted(values)
    if not seq:
        return None
    return dict(mean=statistics.mean(seq), median=statistics.median(seq),
                p95=seq[math.ceil(len(seq)*0.95)-1], p99=seq[math.ceil(len(seq)*0.99)-1],
                maximum=seq[-1], n=len(seq))


def summarize(path, case, frames, diagnostic):
    mode, count, entities, *_ = case
    with path.open(encoding="utf8") as stream:
        rows = list(csv.DictReader(stream))
    if len(rows) != frames or any(int(r["frame"]) != int(rows[0]["frame"]) + j for j, r in enumerate(rows)):
        raise ValueError(f"Missing or unordered frames in {path}")
    data = {key: distribution(int(row[key]) for row in rows) for key in rows[0]
            if key not in ("frame", "stamp", "core0", "core1")}
    wall, gc = data["wall"], data["gc"]
    data["activeGC"] = distribution(int(row["gc"]) for row in rows if int(row["gc"]) > 0)
    data["vmWindows"] = [statistics.mean(int(r["vm"]) for r in rows[j*frames//4:(j+1)*frames//4])
                         for j in range(4)]
    data["assistWall"] = distribution(int(r["wall"]) for r in rows if int(r["assists"]) > 0)
    data["cpuMigrations"] = sum(r["core0"] != r["core1"] for r in rows)
    data["gcOver500us"] = sum(int(r["gc"]) >= 500000 for r in rows)
    data["wallOverBudget"] = sum(int(r["wall"]) >= (1000000 if count else 30000) for r in rows)
    data["worstFrame"] = {key: int(max(rows, key=lambda r: int(r[key]))["frame"]) for key in ("wall", "gc")}
    failures = []
    if not diagnostic:
        if count == 10000 and entities == 1 and mode in ("echo", "callback", "budget", "watchdog", "forward"):
            if wall["mean"] >= 800000: failures.append("mean")
            if wall["p95"] >= 1000000: failures.append("P95")
        if mode == "empty":
            if wall["p95"] >= 20000: failures.append("P95")
            if wall["p99"] >= 30000: failures.append("P99")
        if mode in ("pressure", "burst", "active"):
            windows = data["vmWindows"]
            if all(a < b for a, b in zip(windows, windows[1:])) and windows[-1] > windows[0] + 65536:
                failures.append("sustained VM growth")
        if mode in ("sleep", "pace", "empty", "active", "pressure", "burst"):
            if gc["p95"] >= 100000: failures.append("GC P95")
            if gc["p99"] >= 150000: failures.append("GC P99")
            if gc["maximum"] >= 500000: failures.append("GC max")
            if not data["activeGC"]: failures.append("no GC sample")
            else:
                if data["activeGC"]["p95"] >= 100000: failures.append("active GC P95")
                if data["activeGC"]["p99"] >= 150000: failures.append("active GC P99")
        if mode not in ("pressure", "burst") and data["allocated"]["mean"] >= 1024:
            failures.append("allocation")
    return dict(case=case, csv=path.name, diagnostic=diagnostic, data=data, failures=failures)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("suite", choices=CASES)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--build", type=Path, default=ROOT / "build")
    p.add_argument("--reference", type=Path, help="saved executable and matching Scripts directory")
    p.add_argument("--rounds", type=int, default=3)
    p.add_argument("--detail", action="store_true", help="instrumented run, excluded from timing gates")
    p.add_argument("--native", action="store_true")
    p.add_argument("--watchdog", type=int, default=0)
    p.add_argument("--fixed", action="store_true", help="force fixed GC on candidate")
    p.add_argument("--interval", type=int, choices=(1, 8, 16, 32, 64), default=1)
    p.add_argument("--mode", help="restrict to one fixture")
    args = p.parse_args()
    if args.rounds < 1 or not 0 <= args.watchdog <= 0xffffffff:
        p.error("Invalid rounds or watchdog")
    cases = [c for c in CASES[args.suite] if not args.mode or c[0] == args.mode]
    if not cases:
        p.error("No matching cases")
    args.out.mkdir(parents=True, exist_ok=True)
    print(platform.platform(), platform.processor(), "times in ns, CPU in",
          "cycles" if sys.platform == "win32" else "thread ns", flush=True)
    failures = []
    for k in range(1, args.rounds+1):
        builds = [("current", args.build)]
        if args.reference: builds.insert(0, ("baseline", args.reference))
        for case in cases:
            mode, count, entities, *chunk = case
            for label, directory in (builds if k % 2 else builds[::-1]):
                warm, n = (600, 300) if count else (1000 if mode == "empty" else 600, 36000)
                wd = 50 if mode == "watchdog" else args.watchdog
                path = args.out / ("-".join(map(str, [args.suite, *case, label, k])) + ".csv")
                program = [directory / EXE, mode, count, entities, warm, n, int(args.native), wd,
                           chunk[0] if chunk else 0, int(args.detail), args.interval if label == "current" else 0,
                           int(args.fixed) if label == "current" else 1]
                if label == "baseline" or (directory / "Scripts").is_dir(): program.append(directory / "Scripts")
                command = list(map(str, program))
                with path.open("x", encoding="utf8") as stream:
                    result = subprocess.run(command, stdout=stream, check=False)
                record = dict(command=command, returncode=result.returncode)
                if result.returncode:
                    record["failures"] = ["execution"]
                else:
                    record.update(summarize(path, case, n, args.detail))
                    print(path.stem, "wall", record["data"]["wall"], "GC", record["data"]["gc"],
                          "misses", record["failures"], flush=True)
                path.with_suffix(".json").write_text(json.dumps(record, indent=2), encoding="utf8")
                if record["failures"]: failures.append(record)
    return 1 if any(r["returncode"] for r in failures) else 2 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

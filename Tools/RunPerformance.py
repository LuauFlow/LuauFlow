# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Run serial Release measurements. Exit 1 for test errors and 2 for missed budgets."""
import argparse
import csv
import hashlib
import json
import math
import platform
import statistics
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
EXE = "LuauFlowPerf" + (".exe" if sys.platform == "win32" else "")
CASES = {
    "Perf.MapExecution": [(s, 10000, 1) for s in ("reference", "map", "transform", "mixed")],
    "Perf.MapScaling": [("map", k, e) for k in (100, 1000, 5000, 10000) for e in (1, 100)],
    "Perf.MessageBatch": [(s, 10000, 1) for s in ("echo", "view", "forward")],
    "Perf.MessagePipeline": [("echo", 10000, 1), ("noop", 10000, 1), ("unbound", 10000, 1)],
    "Perf.MessageScaling": [("echo", k, e) for k in (100, 1000, 5000, 10000) for e in (1, 100)],
    "Perf.WatchdogOverhead": [(s, 10000, 1) for s in ("echo", "callback", "budget", "watchdog")],
    "Perf.EmptyStep": [("empty", 0, 0), ("sleep", 0, 100), ("sleep", 0, 2000)],
    "Perf.GCPressure": [("pressure", 0, 0, k) for k in (1024, 8192, 65536)] +
                       [("burst", 0, 0, 65536), ("active", 0, 2000)],
    "Perf.GCMulti": [("multi", 0, 0)],
    "Perf.GCLatency": [("sleep", 0, 100)],
    "Perf.Paced": [("pace", 0, 100), ("pacealloc", 0, 0, 1024)],
    "Perf.RowExecutionCosts": [("row-" + op, 0, 0) for op in
                              ("header", "read", "guardclearread", "lookup", "call", "pcall", "protected", "routewrite")],
    "Perf.PayloadCapacity": [("capacity", 10000, 1, n) for n in (0, 16, 256, 1024, 4096)],
    "Perf.ConsumerSelection": [(s, 10000, 1) for s in ("unbound", "wait", "noop")],
    "Perf.GCController": [("pressure", 0, 0, k) for k in (1024, 8192, 65536)],
    "Perf.GCAttribution": [("pressure", 0, 0, 1024), ("active", 0, 2000)],
}


def distribution(values):
    seq = sorted(values)
    if not seq:
        return None
    return dict(mean=statistics.mean(seq), median=statistics.median(seq),
                p95=seq[math.ceil(len(seq)*0.95)-1], p99=seq[math.ceil(len(seq)*0.99)-1],
                maximum=seq[-1], n=len(seq))


def run_options(mode, native, watchdog, interval, fixed, detail):
    wd = 50 if mode == "watchdog" else watchdog
    return dict(codeGen=native, watchdogMs=wd, clockInterval=interval, fixed=fixed,
                budgetKB=0 if mode.startswith("row-") else 64, diagnostic=detail)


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
    if mode == "empty" or (count == 10000 and entities == 1 and mode in ("echo", "callback", "budget", "watchdog", "forward", "map")):
        data["wallOverBudget"] = sum(int(r["wall"]) >= (1000000 if count else 30000) for r in rows)
    data["worstFrame"] = {key: int(max(rows, key=lambda r: int(r[key]))["frame"]) for key in ("wall", "gc")}
    # Detail-only fields read zero in ordinary builds. Never infer absence of Assist from those.
    if not diagnostic:
        data["assistWall"] = None
    over = [j for j, row in enumerate(rows) if int(row["gc"]) >= 500000]
    if over:
        indices = set()
        for j in over:
            indices.update(range(max(0, j - 120), min(len(rows), j + 121)))
        with path.with_suffix(".window.csv").open("x", newline="", encoding="utf8") as stream:
            writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
            writer.writeheader()
            writer.writerows(rows[j] for j in sorted(indices))
    failures, historical = [], []
    if not diagnostic:
        if count == 10000 and entities == 1 and mode in ("echo", "callback", "budget", "watchdog", "forward", "map"):
            target = failures if mode in ("forward", "map") else historical
            if wall["mean"] >= 800000: target.append("mean")
            if wall["p95"] >= 1000000: target.append("P95")
        if mode == "empty":
            if wall["p95"] >= 20000: failures.append("P95")
            if wall["p99"] >= 30000: failures.append("P99")
        if mode in ("pressure", "burst", "active", "pacealloc"):
            windows = data["vmWindows"]
            if all(a < b for a, b in zip(windows, windows[1:])) and windows[-1] > windows[0] + 65536:
                failures.append("sustained VM growth")
        if mode in ("sleep", "pace", "pacealloc", "empty", "active", "pressure", "burst"):
            if gc["p95"] >= 100000: failures.append("GC P95")
            if gc["p99"] >= 150000: failures.append("GC P99")
            if gc["maximum"] >= 500000: failures.append("GC max")
            if not data["activeGC"]: failures.append("no GC sample")
            else:
                if data["activeGC"]["p95"] >= 100000: failures.append("active GC P95")
                if data["activeGC"]["p99"] >= 150000: failures.append("active GC P99")
        if mode not in ("pressure", "burst", "pacealloc") and data["allocated"]["mean"] >= 1024:
            failures.append("allocation")
    return dict(case=case, csv=path.name, diagnostic=diagnostic, data=data, failures=failures, historical=historical)


def split_worlds(path, frames):
    """Archive the original interleaved run. Require exactly four complete world traces."""
    with path.open(encoding="utf8") as stream:
        for index, chunk in enumerate((0, 1024, 8192, 65536)):
            world = path.with_name(path.stem + f"-world{index}-{chunk}.csv")
            with world.open("x", encoding="utf8") as target:
                header = stream.readline()
                if not header.startswith("frame,"):
                    raise ValueError(f"Missing CSV header for world {index}")
                target.write(header)
                for _ in range(frames):
                    target.write(stream.readline())
            yield world, (("pressure", 0, 0, chunk) if chunk else ("empty", 0, 0))
        if stream.readline():
            raise ValueError("Unexpected world data")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("suite", choices=CASES)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--build", type=Path, default=ROOT / "build")
    p.add_argument("--reference", type=Path, help="saved executable and matching Scripts directory")
    p.add_argument("--reference-mode", choices=("echo", "reference", "forward"),
                   help="compare a mapping to a counterpart in the saved build")
    p.add_argument("--rounds", type=int, default=3)
    p.add_argument("--detail", action="store_true", help="instrumented run, excluded from timing gates")
    p.add_argument("--native", action="store_true")
    p.add_argument("--watchdog", type=int, default=0)
    p.add_argument("--fixed", action="store_true", help="force fixed GC on candidate")
    p.add_argument("--reference-gc", choices=("same", "adaptive", "fixed"), default="same")
    p.add_argument("--interval", type=int, choices=(1, 8, 16, 32, 64), default=1)
    p.add_argument("--gc-kb", type=int, help="explicit GC ceiling for a pressure or burst experiment")
    p.add_argument("--mode", help="restrict to one fixture")
    args = p.parse_args()
    if args.rounds < 1 or not 0 <= args.watchdog <= 0xffffffff:
        p.error("Invalid rounds or watchdog")
    cases = [c for c in CASES[args.suite] if not args.mode or c[0] == args.mode]
    if args.gc_kb is not None and (args.mode not in ("pressure", "burst") or args.reference or
                                   not 1 <= args.gc_kb <= 2097151):
        p.error("--gc-kb requires a single-build pressure or burst run and a positive supported budget")
    if args.reference_mode and (not args.reference or args.mode != "map"):
        p.error("--reference-mode requires --reference and --mode map")
    if args.suite == "Perf.GCMulti" and args.native:
        p.error("The GC isolation fixture runs in the interpreter")
    if args.suite == "Perf.GCAttribution":
        args.detail = True
    if args.reference and not (args.reference / "Scripts/LuauFlow/step.luau").is_file():
        p.error("Reference requires its matching Scripts tree")
    if not cases:
        p.error("No matching cases")
    args.out.mkdir(parents=True, exist_ok=True)
    print(platform.platform(), platform.processor(), "times in ns, CPU in",
          "cycles" if sys.platform == "win32" else "thread ns", flush=True)
    failures = []
    sequence = 0
    for k in range(1, args.rounds+1):
        builds = [("current", args.build)]
        if args.reference: builds.insert(0, ("baseline", args.reference))
        for case in cases:
            for label, directory in (builds if k % 2 else builds[::-1]):
                scenario = (args.reference_mode, *case[1:]) if label == "baseline" and args.reference_mode else case
                mode, count, entities, *chunk = scenario
                warm, n = (600, 300) if count else (1000 if mode == "empty" else 600, 36000)
                if mode.startswith("row-"):
                    warm, n = 30, 100
                fixed = args.fixed
                if label == "baseline" and args.reference_gc != "same":
                    fixed = args.reference_gc == "fixed"
                config = run_options(mode, args.native, args.watchdog, args.interval, fixed, args.detail)
                path = args.out / ("-".join(map(str, [args.suite, *scenario, label, k])) + ".csv")
                program = [directory / EXE, mode, count, entities, warm, n, int(args.native), config["watchdogMs"],
                           chunk[0] if chunk else 0, int(args.detail), args.interval, int(fixed)]
                if label == "baseline" or (directory / "Scripts").is_dir():
                    program.append(directory / "Scripts")
                if args.gc_kb is not None:
                    config["budgetKB"] = args.gc_kb
                    if len(program) == 12:
                        program.append(ROOT / "Scripts")
                    program.append(args.gc_kb)
                command = list(map(str, program))
                sequence += 1
                binary_hash = hashlib.sha256(Path(command[0]).read_bytes()).hexdigest()
                started = time.monotonic_ns()
                with path.open("x", encoding="utf8") as stream:
                    result = subprocess.run(command, stdout=stream, stderr=subprocess.PIPE, text=True, check=False)
                record = dict(command=command, returncode=result.returncode, config=config, warmup=warm, samples=n,
                              sequence=sequence, round=k, startedNs=started, finishedNs=time.monotonic_ns(),
                              executableSHA256=binary_hash)
                expected = "LF_PERF " + mode + " " + " ".join(str(int(v)) for v in config.values())
                record["stderr"] = result.stderr
                # The archived 7C harness predates the configuration echo and silently
                # treats unknown message modes as echo. Only use its original cases.
                legacy = (label == "baseline" and "LF_PERF " not in result.stderr and
                          mode in {"echo", "noop", "unbound", "callback", "budget", "watchdog", "forward",
                                   "view", "sleep", "empty", "active", "burst", "pressure", "pace"})
                if result.returncode or (not legacy and expected not in result.stderr.splitlines()):
                    record["failures"] = ["execution" if result.returncode else "configuration"]
                    record["returncode"] = result.returncode or 1
                    print(path.stem, record["failures"], expected, result.stderr, file=sys.stderr)
                elif mode == "multi":
                    for world, workload in split_worlds(path, n):
                        report = dict(record, workload=workload, world=int(world.stem.split("-world")[-1].split("-")[0]))
                        report.update(summarize(world, workload, n, args.detail))
                        world.with_suffix(".json").write_text(json.dumps(report, indent=2), encoding="utf8")
                        print(world.stem, report["data"]["gc"], report["failures"], flush=True)
                        if label == "current" and report["failures"]:
                            failures.append(report)
                    continue
                else:
                    record.update(summarize(path, scenario, n, args.detail))
                    print(path.stem, "wall", record["data"]["wall"], "GC", record["data"]["gc"],
                          "misses", record["failures"], flush=True)
                path.with_suffix(".json").write_text(json.dumps(record, indent=2), encoding="utf8")
                if record["returncode"] or (label == "current" and record["failures"]): failures.append(record)
    return 1 if any(r["returncode"] for r in failures) else 2 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

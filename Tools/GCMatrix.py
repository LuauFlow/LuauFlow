# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Independent release contract. Historical reconstruction never certifies a new run."""
from collections import Counter
from contextlib import nullcontext
from dataclasses import dataclass
from pathlib import Path
import hashlib
import json
import math
import statistics

SAMPLES = 36000
TEN_MINUTES = 600_000_000_000
WORLDS = (0, 1024, 8192, 65536)
# Independent of the workload registry used by the producer.
PLAN = {
    "Perf.EmptyStep": (3, (("empty", 0), ("sleep", 100), ("sleep", 2000))),
    "Perf.GCPressure": (3, (("pressure", 0, 1024), ("pressure", 0, 8192),
                            ("pressure", 0, 65536), ("burst", 0, 65536), ("active", 2000))),
    "Perf.GCMulti": (3, (("multi", 0),)),
    "Perf.Paced": (1, (("pace", 100), ("pacealloc", 0, 1024))),
}
CONFIG = dict(codeGen=False, watchdogMs=0, clockInterval=1, fixed=False, budgetKB=64, diagnostic=False)


def check(condition, reason):
    if not condition:
        raise ValueError(reason)


def sha(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


@dataclass(frozen=True)
class Run:
    suite: str
    round: int
    order: int
    mode: str
    entities: int
    size: int = 0

    @property
    def warm(self):
        return 1000 if self.mode == "empty" else 600

    @property
    def name(self):
        chunk = f"-{self.size}" if self.size else ""
        return f"{self.suite}-{self.mode}-0-{self.entities}{chunk}-current-{self.round}"

    def worlds(self):
        if self.mode == "multi":
            for i, chunk in enumerate(WORLDS):
                yield i, f"{self.name}-world{i}-{chunk}", ["pressure", 0, 0, chunk] if chunk else ["empty", 0, 0]
        else:
            yield None, self.name, [self.mode, 0, self.entities] + ([self.size] if self.size else [])


def schedule(suite):
    rounds, cases = PLAN[suite]
    for k in range(rounds):
        for i, case in enumerate(cases):
            yield Run(suite, k + 1, k * len(cases) + i + 1, *case)


def identity(row, run, world, name, case, binary, legacy):
    expected = [run.mode, 0, run.entities, run.warm, SAMPLES, 0, 0, run.size, 0, 1, 0]
    cmd = row["command"]
    check(len(cmd) in (12, 13) and cmd[1:12] == list(map(str, expected)), "command")
    check(row["config"] == CONFIG and row["diagnostic"] is False and row["returncode"] == 0, "configuration")
    check(row["case"] == case and row["csv"] == name + ".csv", "case")
    check(row["warmup"] == run.warm and row["samples"] == SAMPLES, "sample count")
    lines = row["stderr"].splitlines()
    check(f"LF_PERF {run.mode} 0 0 1 0 64 0" in lines, "configuration echo")
    if world is not None:
        check(row["workload"] == case, "world workload")
    if legacy:
        return
    check(row["sequence"] == run.order and row["round"] == run.round and row.get("world") == world, "order")
    check(row["executableSHA256"] == binary and binary, "binary hash")
    check(f"LF_CASE 0 {run.entities} {run.warm} {SAMPLES} {run.size}" in lines, "workload echo")
    if world is not None:
        check([s for s in lines if s.startswith("LF_WORLD ")] ==
              [f"LF_WORLD {i} {chunk}" for i, chunk in enumerate(WORLDS)], "world order")
    if run.mode in ("pace", "pacealloc"):
        durations = [int(s.split()[1]) for s in lines if s.startswith("LF_PACED_NS ")]
        check(len(durations) == 1 and TEN_MINUTES <= durations[0] <= row["finishedNs"] - row["startedNs"],
              "paced duration")


def pace(stamps):
    # 36,000 starts have 35,999 intervening periods. Check the schedule as well
    # as the program's own end timestamp, which includes the last sleep.
    check(len(stamps) == SAMPLES, "paced count")
    errors = [abs(t - stamps[0] - (j * 1_000_000_000 // 60)) for j, t in enumerate(stamps)]
    check(errors[-1] < 100_000_000 and sorted(errors)[int(.99 * SAMPLES)] < 50_000_000, "paced cadence")


def percentile(values, pct):
    return sorted(values)[math.ceil(len(values) * pct / 100) - 1]


def verify_allocation(case, frame, new):
    if case[0] in ("pressure", "burst", "pacealloc"):
        expected = case[0] != "burst" or frame % 600 < 60
        # Fixtures allocate exactly one buffer, plus the allocator header.
        if expected:
            check(case[3] <= new < case[3] + 1024, f"allocation size at {frame}")
        else:
            check(new < case[3], f"unexpected burst at {frame}")


def scan(path, run, world, case, platform, raw=None, release=False):
    peak = 0
    stamps, wall, gc, vm, alloc = [], [], [], [], []
    counts, events = Counter(), []
    with path.open("rb") as stream:
        header = next(stream, b"")
        columns = header.decode().strip().split(",")
        check(columns[:12] == "frame stamp wall cpu submit begin verifyEnd gc vm allocated core0 core1".split(),
              "CSV header")
        if release:
            check(columns[-1] == "peakVM" and len(set(columns)) == len(columns) and "gcTid" in columns,
                  "formal header")
            zeros = b"".join(b"-1," if k in ("gcCore0", "gcCore1") else b"0," for k in columns[12:-1])
        if raw is not None:
            check(header == raw.readline(), "world header")
        end = -1
        for index, line in enumerate(stream):
            if raw is not None:
                check(line == raw.readline(), "world trace differs from original")
            check(line.count(b",") == len(columns) - 1, "truncated CSV")
            values = line.split(b",", 12)
            frame, stamp, duration, cpu, _, _, _, elapsed, size, new, first, last = map(int, values[:12])
            if release:
                check(values[12].startswith(zeros), "instrumented trace in release samples")
                high = int(values[12][len(zeros):])
                check(high >= size > 0 and high >= peak, "invalid VM high water mark")
                peak = high
            check(frame == run.warm + 2 + index and stamp > 0 and stamp >= end, "frame or stamp")
            check(0 <= elapsed <= duration and duration > 0 and min(size, new, cpu, first, last) >= 0, "counters")
            verify_allocation(case, frame, new)
            end = stamp + duration
            stamps.append(stamp)
            wall.append(duration)
            gc.append(elapsed)
            vm.append(size)
            alloc.append(new)
            migrated = first != last
            gap = duration - cpu if platform == "linux" else None
            counts["migrations"] += migrated
            counts["gc100us"] += elapsed >= 100000
            offset = 4_000_000 - stamp % 4_000_000
            if platform == "linux" and run.mode != "active":
                counts["shortFrames"] += 1
                counts["nearBoundary"] += offset <= 20000
                counts["shortMigrations"] += migrated
                counts["nearMigrations"] += migrated and offset <= 20000
                counts["crossMigrations"] += migrated and offset <= duration
            if elapsed >= 500000 or (gap is not None and gap >= 500000):
                counts["gc500us"] += elapsed >= 500000
                if gap is not None and gap >= 500000:
                    counts["cpuGap500us"] += 1
                    counts["activeGaps"] += run.mode == "active"
                events.append(dict(run=run.name, world=world, frame=frame, stamp=stamp, wall=duration, cpu=cpu,
                                   gapNs=gap, gc=elapsed, vm=size, allocated=new, cores=[first, last],
                                   nextBoundaryNs=offset if platform == "linux" else None))
    check(len(stamps) == SAMPLES, "incomplete frame series")
    if run.mode in ("pace", "pacealloc"):
        pace(stamps)
    live = [v for v in gc if v]
    check(live, "no active GC samples")
    failures = []
    if max(gc) >= 500000:
        failures.append("GC max")
    for values, prefix in [(gc, "GC"), (live, "active GC")]:
        for pct, limit in [(95, 100000), (99, 150000)]:
            if percentile(values, pct) >= limit:
                failures.append(f"{prefix} P{pct}")
    if case[0] == "empty":
        for pct, limit in [(95, 20000), (99, 30000)]:
            if percentile(wall, pct) >= limit:
                failures.append(f"P{pct}")
    if case[0] not in ("pressure", "burst", "pacealloc") and statistics.mean(alloc) >= 1024:
        failures.append("allocation")
    if case[0] in ("pressure", "burst", "active", "pacealloc"):
        means = [statistics.mean(vm[i*SAMPLES//4:(i+1)*SAMPLES//4]) for i in range(4)]
        if all(a < b for a, b in zip(means, means[1:])) and means[-1] > means[0] + 65536:
            failures.append("sustained VM growth")
    metrics = dict(gc=max(gc), wall=max(wall), activeGC=len(live), gcMean=statistics.mean(gc))
    metrics.update(gc95=percentile(gc, 95), gc99=percentile(gc, 99), executed95=percentile(live, 95),
                   executed99=percentile(live, 99), wall95=percentile(wall, 95), wall99=percentile(wall, 99),
                   allocated=statistics.mean(alloc), peakVM=peak if release else None)
    return metrics, failures, counts, events, stamps, wall


def timeline(directory, run, events):
    frames = set()
    for event in events:
        frames.update(range(event["frame"] - 120, event["frame"] + 121))
    if not frames:
        return []
    output = []
    for world, name, _ in run.worlds():
        with (directory / (name + ".csv")).open() as stream:
            columns = next(stream).strip().split(",")[:12]
            for line in stream:
                if int(line.partition(",")[0]) in frames:
                    output.append(dict(world=world, **dict(zip(columns, map(int, line.split(",", 12)[:12])))))
    return sorted(output, key=lambda row: row["stamp"])


def provenance(root, manifest, system):
    bundle = root / "bundle.json"
    env = root / "environment.json"
    check(sha(bundle) == manifest["bundle"] == manifest["endBundle"], "bundle integrity")
    inventory = json.loads(bundle.read_text(encoding="utf8"))
    exe = "LuauFlowPerf.exe" if system == "windows" else "LuauFlowPerf"
    library = "luauflow.dll" if system == "windows" else "libluauflow.so"
    check(inventory[exe] == manifest["executableSHA256"] and inventory[library] and
          all(any(k.startswith(p) for k in inventory) for p in ("Protocols/", "Scripts/", "Tools/")), "packaging")
    check(sha(env) == manifest["environmentSHA256"], "environment integrity")
    record = json.loads(env.read_text(encoding="utf8"))
    samples = record["samples"]
    first, last = samples[0], samples[-1]
    check(last[0] - first[0] >= 60 and all(0 < b[0] - a[0] <= 5 for a, b in zip(samples, samples[1:])),
          "short or interrupted idle observation")
    idle, total = last[1] - first[1], last[2] - first[2]
    check(total > 0 and .90 * total < idle <= total and record["quiet"] and not record["conflicts"]
          and record["cpuBusy"] == (total - idle) / total, "load before release")
    before, after = record["machine"], manifest["endEnvironment"]
    check(before["uname"] == manifest["uname"] == after["uname"] and
          before["defaultScheduling"] and after["defaultScheduling"] and
          before["affinity"] == after["affinity"], "execution environment")
    check(0 <= manifest["started"] - record["endUTC"] < 15, "stale preflight")
    if before.get("hypervisor") == "WSL2":
        check(manifest["filesystems"] == ["ext2/ext3"] * 2, "non-local WSL filesystem")


def audit(root, legacy=False):
    root = Path(root)
    manifest = json.loads((root / "matrix.json").read_text(encoding="utf8"))
    platform = manifest["uname"][0].lower()
    check(platform in ("windows", "linux") and manifest["completed"], "incomplete matrix")
    check(manifest["plan"] == [[s, n] for s, (n, _) in PLAN.items()], "matrix plan")
    check([s["suite"] for s in manifest["runs"]] == list(PLAN), "suite order")
    if not legacy:
        provenance(root, manifest, platform)
    counts, rows, events, windows = Counter(), [], [], {}
    last, binary = 0, manifest.get("executableSHA256")
    for suite_info in manifest["runs"]:
        suite = suite_info["suite"]
        directory = root / suite
        wanted = {name + ".json" for run in schedule(suite) for _, name, _ in run.worlds()}
        check(wanted == {p.name for p in directory.glob("*.json")}, suite + " identities")
        check(suite_info["valid"] and suite_info["records"] == len(wanted), suite + " execution")
        suite_failed = False
        for run in schedule(suite):
            group, alerts = [], []
            original = directory / (run.name + ".csv")
            with original.open("rb") if run.mode == "multi" else nullcontext() as raw:
                for world, name, case in run.worlds():
                    row = json.loads((directory / (name + ".json")).read_text(encoding="utf8"))
                    try:
                        identity(row, run, world, name, case, binary, legacy)
                        if not legacy:
                            check(row["command"][0] == manifest["program"] and
                                  row["command"][12:] == [manifest["scripts"]], "bundle paths")
                            if world in (None, 0):
                                check(last <= row["startedNs"] < row["finishedNs"], "run order")
                                first, last = row["startedNs"], row["finishedNs"]
                            else:
                                check((first, last) == (row["startedNs"], row["finishedNs"]), "world provenance")
                        metrics, failures, stats, anomalies, stamps, wall = scan(
                            directory / (name + ".csv"), run, world, case, platform, raw, release=not legacy)
                        if not legacy:
                            check(row["startedNs"] <= stamps[0] and stamps[-1] + wall[-1] <= row["finishedNs"],
                                  "sample outside measured process lifetime")
                        data = row["data"]
                        check(metrics["gc"] == data["gc"]["maximum"] and metrics["wall"] == data["wall"]["maximum"]
                              and metrics["activeGC"] == data["activeGC"]["n"]
                              and metrics["gcMean"] == data["gc"]["mean"], "CSV summary mismatch")
                        if not legacy:
                            check(data["peakVM"]["maximum"] == metrics["peakVM"], "allocator high water mark")
                        check(sorted(row["failures"]) == sorted(failures), "gate mismatch")
                        group.append((stamps, wall))
                        counts.update(stats)
                        alerts.extend(anomalies)
                        suite_failed |= bool(failures)
                        rows.append(dict(name=name, failures=failures, **metrics))
                    except (KeyError, IndexError, ValueError, TypeError) as err:
                        raise ValueError(f"{name}: {err}") from err
                if raw:
                    check(not raw.readline(), "extra world")
                    for index in range(SAMPLES):
                        for w in range(4):
                            if index or w:
                                start, duration = group[w-1]
                                prev = index if w else index-1
                                check(start[prev] + duration[prev] <= group[w][0][index], "world interleaving")
            events.extend(alerts)
            if run.mode == "multi" and alerts:
                windows[run.name] = timeline(directory, run, alerts)
        check(suite_info["exit"] == (2 if suite_failed else 0), suite + " exit")
    check(len(rows) == 38, "matrix size")
    return dict(historical=legacy, platform=platform, cpuUnit="cycles" if platform == "windows" else "ns",
                frames=SAMPLES * len(rows), passed=sum(not r["failures"] for r in rows),
                peakGC=max(r["gc"] for r in rows), counts=counts, runs=rows, events=events, windows=windows)


def write_report(root, output, legacy=False):
    result = audit(root, legacy)
    Path(output).write_text(json.dumps(result, indent=2), encoding="utf8")
    print(json.dumps({k: v for k, v in result.items() if k not in ("runs", "windows", "events")}))
    return 0 if result["passed"] == 38 else 2


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--historical", action="store_true", help="pre-identity data, never for release")
    args = parser.parse_args()
    if args.out.exists():
        parser.error("Choose a new report path")
    raise SystemExit(write_report(args.root, args.out, args.historical))

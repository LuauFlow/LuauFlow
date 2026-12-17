# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Serial release companions and independent evaluation of both completed GC matrices.

The paired pressure experiment measures regression against the supplied frozen
reference. Its diagnostic pass measures allocation assists only. Neither pass
contributes samples to, or replaces a failure in, the formal wall-clock matrix.
"""
import argparse
import csv
import json
from pathlib import Path, PureWindowsPath, PurePosixPath
import statistics
import subprocess
import sys
import time

import GCEnvironment as env
from GCMatrix import CONFIG, PLAN, SAMPLES, audit, check, percentile, sha, verify_allocation

MESSAGES = (("map", "map", 0), ("map50", "map", 50), ("forward", "forward", 0))
PRESSURE = PLAN["Perf.GCPressure"][1]


def read(path):
    return json.loads(path.read_text(encoding="utf8"))


def snapshot(ref, bundle):
    reference = read(ref / "sha256.json")
    tools = read(bundle / "bundle.json")
    for name, digest in tools.items():
        if name.startswith(("Scripts/", "Protocols/")) or name == env.LIBRARY:
            check(reference[name] == sha(ref / name) == digest, "incompatible frozen asset " + name)
    check(sha(ref / env.BINARY) == reference[env.BINARY], "changed reference executable")
    return dict(bundle=env.verify(bundle), candidate=tools[env.BINARY], baseline=reference[env.BINARY],
                candidateRoot=str(bundle), baselineRoot=str(ref),
                reference=sha(ref / "sha256.json"), platform=sys.platform)


def run(out, reference):
    bundle = env.ROOT
    reference = reference.resolve()
    out.mkdir(parents=True)
    state = snapshot(reference, bundle)
    checks = []
    for label, mode, watchdog in MESSAGES:
        suite = "Perf.MapExecution" if mode == "map" else "Perf.MessageBatch"
        checks.append((label, suite, "--mode", mode, "--watchdog", str(watchdog)))
    checks += [("pressure", "Perf.GCPressure", "--reference", str(reference)),
               ("assist", "Perf.GCPressure", "--reference", str(reference), "--detail", "--rounds", "1")]
    record = dict(start=time.time(), identity=state, runs={})
    for label, suite, *options in checks:
        print(time.ctime(), label, flush=True)
        command = [sys.executable, "-B", str(bundle / "Tools/RunPerformance.py"), suite, "--out", str(out / label),
                   "--build", str(bundle), *options]
        with (out / f"{label}.log").open("x", encoding="utf8") as log:
            status = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, check=False).returncode
        record["runs"][label] = status
        (out / "execution.json").write_text(json.dumps(record, indent=2), encoding="utf8")
        check(status in (0, 2), f"execution error in {label}")
    check(state == snapshot(reference, bundle), "candidate or reference changed")
    record["end"] = time.time()
    (out / "execution.json").write_text(json.dumps(record, indent=2), encoding="utf8")
    print("Companion runs complete", record["runs"], flush=True)


def sample(path, case, details, watchdog, binary, sequence, iteration, root, legacy=False):
    row = read(path)
    size = 300 if case[1] else SAMPLES
    check(row["returncode"] == 0 and row["case"] == case and row["warmup"] == 600 and row["samples"] == size,
          f"workload mismatch in {path}")
    check(row["round"] == iteration and row["sequence"] == sequence and row["executableSHA256"] == binary,
          f"provenance in {path}")
    config = dict(CONFIG, diagnostic=details, watchdogMs=watchdog)
    check(row["config"] == config and row["diagnostic"] == details and
          f"LF_PERF {case[0]} 0 {watchdog} 1 0 64 {int(details)}" in row["stderr"].splitlines(), "policy mismatch")
    cmd = row["command"]
    mode, count, entities, *tail = case
    chunk = tail[0] if tail else 0
    expected = [mode, count, entities, 600, size, 0, watchdog, chunk, int(details), 1, 0]
    windows = "\\" in root
    folder = (PureWindowsPath if windows else PurePosixPath)(root)
    executable = "LuauFlowPerf.exe" if windows else "LuauFlowPerf"
    check(cmd == list(map(str, [folder / executable, *expected, folder / "Scripts"])), "companion command")
    if not legacy:
        check([s for s in row["stderr"].splitlines() if s.startswith("LF_CASE ")] ==
              [f"LF_CASE {count} {entities} 600 {size} {chunk}"], "observed workload")
    check(row["csv"] == path.with_suffix(".csv").name, "sample path")
    wall, peak, assists, assist_ns, prev = [], 0, 0, 0, row["startedNs"]
    with path.with_suffix(".csv").open(newline="") as stream:
        reader = csv.reader(stream)
        header = next(reader)
        pos = {name: i for i, name in enumerate(header)}
        stages = [pos["assist" + n] for n in ("Pause", "Mark", "Remark", "Atomic", "Sweep")]
        for i, cells in enumerate(reader):
            frame, stamp, duration = map(int, cells[:3])
            check(len(cells) == len(header) and frame == 602 + i and duration > 0 and stamp >= prev, "frame series")
            prev = stamp + duration
            verify_allocation(case, frame, int(cells[pos["allocated"]]))
            wall.append(duration)
            check(int(cells[pos["peakVM"]]) >= int(cells[pos["vm"]]) > 0, "VM peak")
            peak = max(peak, int(cells[pos["peakVM"]]))
            if details:
                check(int(cells[pos["heap"]]) > 0 and int(cells[pos["safepoints"]]), "missing diagnostic counters")
                assists += int(cells[pos["assists"]])
                assist_ns += sum(int(cells[j]) for j in stages)
            else:
                check(not int(cells[pos["heap"]]), "unexpected diagnostics")
    check(len(wall) == size and prev <= row["finishedNs"], "missing or out-of-run paired samples")
    return dict(mean=statistics.mean(wall), p95=percentile(wall, 95), p99=percentile(wall, 99),
                vm=peak, assists=assists if details else None, assistNs=assist_ns if details else None,
                failures=row["failures"], start=row["startedNs"], end=row["finishedNs"])


def regressions(before, after):
    return [key for key in ("p99", "vm") if after[key] * 100 > before[key] * 105]


def messages(row):
    return row["mean"] < 800000 and row["p95"] < 1000000 and not row["failures"]


def companion_report(root, bundle, baseline, system):
    record = read(root / "execution.json")
    source = record["identity"]
    check(record["start"] < record["end"] and source["bundle"] == bundle and
          source["reference"] == sha(baseline / "sha256.json"), "wrong comparison bundle")
    key = "LuauFlowPerf.exe" if system == "windows" else "LuauFlowPerf"
    check(source["baseline"] == read(baseline / "sha256.json")[key] == sha(baseline / key), "wrong reference")
    check(set(record["runs"]) == {"map", "map50", "forward", "pressure", "assist"} and
          set(record["runs"].values()) <= {0, 2}, "companion execution")
    failures, throughput, experiments, findings = [], {}, {}, []
    previous = 0
    for label, mode, watchdog in MESSAGES:
        suite = "MapExecution" if mode == "map" else "MessageBatch"
        output = []
        for k in range(1, 4):
            path = root / label / f"Perf.{suite}-{mode}-10000-1-current-{k}.json"
            r = sample(path, [mode, 10000, 1], False, watchdog, source["candidate"], k, k, source["candidateRoot"])
            check(previous <= r["start"] < r["end"], "message order")
            previous = r["end"]
            if not messages(r):
                failures.append(f"{label} round {k}")
            output.append(r)
        throughput[label] = output
    for group, rounds in (("pressure", 3), ("assist", 1)):
        detailed = group == "assist"
        seq = 0
        for n in range(1, rounds + 1):
            for scenario in PRESSURE:
                mode, entities, *chunk = scenario
                case = [mode, 0, entities, *chunk]
                name = "-".join(map(str, case))
                entry = experiments.setdefault(name, dict(current=[], baseline=[], assist={}))
                for build in (("baseline", "current") if n % 2 else ("current", "baseline")):
                    path = root / group / f"Perf.GCPressure-{name}-{build}-{n}.json"
                    binary = source["baseline" if build == "baseline" else "candidate"]
                    seq += 1
                    r = sample(path, case, detailed, 0, binary, seq, n,
                               source["baselineRoot" if build == "baseline" else "candidateRoot"], build == "baseline")
                    check(previous <= r["start"] < r["end"], "paired order")
                    previous = r["end"]
                    if detailed:
                        entry["assist"][build] = r
                    else:
                        entry[build].append(r)
                    if r["failures"]:
                        findings.append(dict(path=path.name, flags=r["failures"]))
    for name, entry in experiments.items():
        for side in ("baseline", "current"):
            entry[side + "Median"] = {k: statistics.median(r[k] for r in entry[side]) for k in ("p99", "vm")}
        entry["regressions"] = regressions(entry["baselineMedian"], entry["currentMedian"])
        failures.extend(name + " " + key for key in entry["regressions"])
        previous, latest = (entry["assist"][v] for v in ("baseline", "current"))
        if latest["assistNs"] > previous["assistNs"]:
            findings.append(dict(case=name, flags=["Review Assist time against repeated phase data"],
                                 baselineNs=previous["assistNs"], candidateNs=latest["assistNs"]))
        if latest["assists"] > previous["assists"]:
            failures.append(name + " assist count needs investigation")
        if any("sustained VM growth" in row["failures"] for row in entry["current"]):
            failures.append(name + " sustained VM growth")
    return dict(messages=throughput, experiments=experiments, findings=findings, failures=failures,
                start=record["start"], end=record["end"], executable=source["candidate"])


def evaluate(matrix, comparisons, baseline, side):
    summary = audit(matrix)
    meta = read(matrix / "matrix.json")
    check(summary["platform"] == side and summary["frames"] == 1368000, "platform or population")
    if side == "linux":
        check(meta["endEnvironment"].get("hypervisor") == "WSL2", "expected the WSL2 release platform")
    measurements = companion_report(comparisons, meta["bundle"], baseline, side)
    check(measurements["executable"] == meta["executableSHA256"], "matrix and companion executable mismatch")
    inventory = read(matrix / "bundle.json")
    frozen = read(baseline / "sha256.json")
    for name in ("Scripts/", "Protocols/"):
        check({k: v for k, v in inventory.items() if k.startswith(name)} ==
              {k: v for k, v in frozen.items() if k.startswith(name)}, "reference scripts or protocols changed")
    tools = {k: v for k, v in inventory.items() if k.startswith("Tools/")}
    failures = [item["name"] for item in summary["runs"] if item["failures"]]
    pressure = [r["gcMean"] for r in summary["runs"] if r["name"].startswith(
        "Perf.GCPressure-pressure-0-0-1024-")]
    check(len(pressure) == 3, "1 KiB group")
    if statistics.median(pressure) > 2000:
        failures.append("1 KiB mean")
    return dict(matrix=summary, tools=tools, companions=measurements, failures=failures + measurements["failures"],
                mean1KiB=pressure, started=meta["started"], finished=meta["finished"])


def combined(results):
    win, wsl = (results[s] for s in ("windows", "linux"))
    check(win["tools"] == wsl["tools"], "mismatched analysis and benchmark tools")
    check(win["companions"]["start"] < win["companions"]["end"] <=
          wsl["companions"]["start"] < wsl["companions"]["end"] <= win["started"] <
          win["finished"] <= wsl["started"] < wsl["finished"], "overlap or wrong platform order")
    return all(not r["failures"] and r["matrix"]["passed"] == 38 and
               r["matrix"]["peakGC"] < 500000 for r in (win, wsl))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    collect = commands.add_parser("collect")
    collect.add_argument("--out", type=Path, required=True)
    collect.add_argument("--reference", type=Path, required=True)
    assess = commands.add_parser("assess")
    assess.add_argument("root", type=Path, help="performance directory with matrices and companion directories")
    assess.add_argument("--reference", type=Path, required=True)
    assess.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "collect":
        run(args.out, args.reference)
        return 0
    results = {s: evaluate(args.root / (s + "-matrix"), args.root / (s + "-companions"), args.reference, s)
               for s in ("windows", "linux")}
    passed = combined(results)
    with args.out.open("x", encoding="utf8") as stream:
        json.dump(dict(performancePassed=passed, platforms=results), stream, indent=2)
    for side, result in results.items():
        print(side, result["matrix"]["passed"], result["matrix"]["peakGC"], result["failures"])
    return 0 if passed else 2


if __name__ == "__main__":
    sys.exit(main())

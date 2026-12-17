# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Run the complete serial GC release matrix. Never combine partial runs or filter wall-clock spikes."""
import argparse
import json
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import time

from RunPerformance import EXE, ROOT
from GCMatrix import PLAN, sha, write_report
from GCEnvironment import check_mount, environment, observe, verify


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if not (args.build / EXE).is_file():
        parser.error("Release performance executable missing")
    args.out.mkdir(parents=True, exist_ok=False)
    args.build = args.build.resolve()
    if args.build != ROOT:
        parser.error("Use the copy of Tools/RunGCMatrix.py inside the frozen GCEnvironment.py --pack bundle")
    mounts = [check_mount(p) for p in (args.build, args.out)]
    frozen = verify(args.build)
    shutil.copyfile(args.build / "bundle.json", args.out / "bundle.json")
    print("Observing default scheduling and system load for 60 seconds", flush=True)
    quiet = observe()
    snapshot = args.out / "environment.json"
    snapshot.write_text(json.dumps(quiet, indent=2), encoding="utf8")
    if not quiet["quiet"]:
        parser.error("Not starting. See environment.json for CPU load, conflicts and scheduling")
    suites = [(key, n) for key, (n, _) in PLAN.items()]
    binary = sha(args.build / EXE)
    report = dict(platform=platform.platform(), uname=list(platform.uname()), started=time.time(),
                  plan=suites, executableSHA256=binary, completed=False, runs=[],
                  program=str(args.build / EXE), scripts=str(args.build / "Scripts"), filesystems=mounts,
                  bundle=frozen, environmentSHA256=sha(snapshot))
    manifest = args.out / "matrix.json"
    manifest.write_text(json.dumps(report, indent=2), encoding="utf8")
    for suite, rounds in suites:
        directory = args.out / suite
        cmd = [sys.executable, str(ROOT / "Tools/RunPerformance.py"), suite, "--build", str(args.build),
               "--out", str(directory), "--rounds", str(rounds)]
        print(f"Running {suite}, {rounds} round(s)", flush=True)
        if verify(args.build) != frozen:
            raise RuntimeError("Frozen bundle changed")
        start = time.monotonic()
        with (args.out / (suite + ".log")).open("x", encoding="utf8") as log:
            rc = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=False).returncode
        files = sorted(directory.glob("*.json"))
        expected = {"Perf.EmptyStep": 9, "Perf.GCPressure": 15, "Perf.GCMulti": 12, "Perf.Paced": 2}[suite]
        valid = len(files) == expected
        failures = []
        for file in files:
            row = json.loads(file.read_text(encoding="utf8"))
            if row.get("returncode") or row.get("diagnostic") or row["samples"] != 36000:
                valid = False
            if row.get("failures"):
                failures.append([file.name, row["failures"]])
        elapsed = time.monotonic() - start
        if suite == "Perf.Paced" and elapsed < 1200:
            valid = False
        report["runs"].append(dict(suite=suite, seconds=elapsed, exit=rc, valid=valid,
                                   records=len(files), failures=failures))
        manifest.write_text(json.dumps(report, indent=2), encoding="utf8")
        print(f"{suite} exit {rc}, validated {valid}, failures {failures}", flush=True)
    report.update(completed=True, finished=time.time(), endEnvironment=environment(), endBundle=verify(args.build))
    manifest.write_text(json.dumps(report, indent=2), encoding="utf8")
    if any(not r["valid"] or r["exit"] not in (0, 2) for r in report["runs"]):
        return 1
    if sha(args.build / EXE) != binary:
        print("Performance executable changed during run", file=sys.stderr)
        return 1
    try:
        return write_report(args.out, args.out / "audit.json")
    except (KeyError, OSError, ValueError, TypeError) as err:
        print(f"Invalid matrix: {err}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())

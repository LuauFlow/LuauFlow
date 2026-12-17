# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Match only events from a single guest capture. Times are nanoseconds."""
import argparse
from bisect import bisect_left
from collections import defaultdict
import csv
import json
from pathlib import Path
import re

from GCMatrix import check, sha


def overlap(intervals, begin, end):
    total = 0
    for a, b in sorted(intervals):
        total += max(0, min(end, b) - max(begin, a))
        begin = max(begin, b)
    return total


def parse_events(lines, tid, token):
    switches, interrupts, points = [], [], []
    off = None
    wake = None
    matched = False
    nested = defaultdict(list)
    pattern = re.compile(r"-(\d+)\s+\[(\d+)\]\s+\S+\s+(\d+)\.(\d+): (\w+): (.*)")
    for line in lines:
        match = pattern.search(line)
        if not match:
            continue
        current, cpu, sec, frac, kind, info = match.groups()
        t = int(sec) * 10**9 + int(frac.ljust(9, "0"))
        if kind == "sched_switch":
            prev, state, name, after = re.search(
                r"prev_pid=(\d+) .*?prev_state=(\S+) ==> next_comm=(.+?) next_pid=(\d+)", info).groups()
            if int(after) == tid:
                matched |= name == token
                if off is not None:
                    start, status, task = off
                    check(t >= start, "backwards context switch")
                    switches.append((start, t, status, task, wake))
                    off = wake = None
            elif int(prev) == tid:
                check(off is None, "missing switch-in")
                off = (t, state, name)
        elif kind.startswith("sched_"):
            if not re.search(rf"\bpid={tid}\b", info):
                continue
            if kind.startswith("sched_wakeup") and off and wake is None:
                wake = t
            points.append((t, kind, info))
        elif int(current) == tid:
            if kind.endswith(("_entry", "_exit")):
                family, edge = kind.rsplit("_", 1)
                key = (family, cpu)
                if edge == "entry":
                    nested[key].append(t)
                elif nested[key]:
                    interrupts.append((nested[key].pop(), t, family))
            elif kind in ("page_fault_user", "mm_vmscan_direct_reclaim_begin", "mm_vmscan_direct_reclaim_end"):
                points.append((t, kind, ""))
    check(matched, "missing TID mapping handshake")
    check(off is None or off[1] in ("Z", "X"), "trace ends during a wait")
    return switches, interrupts, sorted(points)


def classify(row, events, gc, valid):
    switches, interrupts, points = events
    start = row["gcStart"] if gc else row["stamp"]
    stop = row["gcEnd"] if gc else start + row["wall"]
    elapsed = row["gc"] if gc else row["wall"]
    # SampleGC brackets the actual timer. Intersect every possible placement of
    # that timer. Discard another microsecond on either side for ftrace rounding.
    left, right = stop - elapsed + 1000, start + elapsed - 1000
    usable = valid and 0 < elapsed <= stop - start and left < right
    result = dict(start=start, end=stop, duration=elapsed, evidence="insufficient")
    if not usable:
        return result
    waits = [(a, b) for a, b, *_ in switches if a < stop and b > start]
    ready = [(a if state.startswith("R") else wake, b)
             for a, b, state, _, wake in switches if state.startswith("R") or wake is not None]
    irqs = [(a, b) for a, b, _ in interrupts if a < stop and b > start]
    outside = overlap(waits, left, right)
    queued = overlap(ready, left, right)
    irq = overlap(irqs + waits, left, right) - outside
    at = bisect_left(points, (left,))
    evidence = []
    while at < len(points) and points[at][0] < right:
        evidence.append(points[at])
        at += 1
    if queued > elapsed // 2:
        result["evidence"] = "runnable-wait"
    elif outside > elapsed // 2:
        result["evidence"] = "off-cpu"
    elif irq > elapsed // 2:
        result["evidence"] = "interrupt-overlap"
    elif outside or irq:
        result["evidence"] = "partial-overlap"
    result.update(offCpuNs=outside, outerOffCpuNs=overlap(waits, start, stop), runnableNs=queued,
                  interruptNs=irq, events=evidence, switches=[s for s in switches if s[0] < stop and s[1] > start])
    return result


def intervals(row, control, gap):
    if not control and row["gc"] >= 100000:
        yield "gc"
    if (gap is not None and gap >= 500000) or (control and row["wall"] >= 500000):
        yield "step"


def analyze(folder):
    capture = json.loads((folder / "capture.json").read_text())
    kernel = capture["kernel"]
    files = {name: sha(folder / name) for name in ("frames.csv", "events.txt", "stderr.txt")}
    if "sha256" in capture:
        check(files == capture["sha256"], "mismatched capture files")
    count = sum(sum(s[key] for key in ("dropped events", "overrun", "commit overrun"))
                for s in kernel["buffers"].values())
    stderr = (folder / "stderr.txt").read_text()
    tid = int(next(line for line in stderr.splitlines() if line.startswith("LF_CLOCK ")).split()[-1])
    check(tid == kernel["tid"], "wrong workload")
    check(not any(capture[key] for key in ("exit", "traceExit", "relayExit")), "incomplete run")
    check(capture["diagnostic"] and capture["mode"] == capture["target"][1] and
          capture["level"] == int(capture["target"][9]), "unexpected diagnostic workload")
    check(kernel["token"] and kernel["traceTid"] > 0, "missing kernel task")
    complete = not count and bool(kernel["buffers"]) and "[mono]" in kernel["clock"]
    blocked = []
    try:
        with (folder / "events.txt").open(encoding="utf8", errors="replace") as source:
            lines = source.readlines()
            expected = sum(s["entries"] for s in kernel["buffers"].values())
            emitted = sum(bool(line.strip()) and not line.startswith("#") for line in lines)
            check(expected == emitted, "incomplete trace export")
            events = parse_events(lines, kernel["traceTid"], kernel["token"])
    except (ValueError, AttributeError) as err:
        complete = False
        blocked.append(str(err))
        events = ([], [], [])
    if not complete and not blocked:
        blocked.append("loss, no buffers or unsupported trace clock")
    results = []
    control = capture["mode"] == "control"
    target = int(capture["target"][5])
    frames, peak, worlds, segments = 0, 0, {}, 0
    important = set()
    last = {}
    outside = 0
    with (folder / "frames.csv").open() as stream:
        for cells in csv.reader(stream):
            if cells[0] in ("frame", "stamp"):
                header = cells
                segments += 1
                continue
            check(len(cells) == len(header), "bad probe output")
            row = dict(zip(header, map(int, cells)))
            frames += 1
            if not control:
                world = row["world"]
                check(world == (frames - 1) // target and row["frame"] == 602 + (frames-1) % target, "frame order")
                check(row["runtimeId"] == worlds.setdefault(world, row["runtimeId"]), "runtime changed")
                check(row["gcTid"] == tid if row["gcSegments"] else row["gcTid"] == 0, "interval TID")
            identity = row.get("world", 0)
            check(row["stamp"] >= last.get(identity, 0), "backwards probe clock")
            last[identity] = row["stamp"] + row["wall"]
            if not kernel["start"] <= row["stamp"] <= last[identity] <= kernel["end"]:
                outside += 1
            peak = max(peak, row.get("gc", 0))
            gap = row["wall"] - row["threadNs"] if row["threadNs"] >= 0 else None
            for source in intervals(row, control, gap):
                valid = complete
                if source == "gc":
                    valid &= row["stamp"] <= row["gcStart"] <= row["gcEnd"] <= last[identity]
                result = classify(row, events, source == "gc", valid)
                result.update(world=row.get("world"), frame=row.get("frame"), runtime=row.get("runtimeId"),
                              source=source, cpuGapNs=gap, sample=row)
                results.append(result)
            if not control and (row["gc"] >= 500000 or gap is not None and gap >= 500000):
                important.update(range(row["frame"]-120, row["frame"]+121))
    check(not outside, "samples outside trace lifetime")
    if control:
        info = next(x for x in stderr.splitlines() if x.startswith("LF_CONTROL ")).split()
        check(int(info[2]) >= target * 10**9 and int(info[6]) == 0, "control overflow or wrong duration")
    else:
        expected = 4 if capture["mode"] == "multi" else 1
        check(segments == len(set(worlds.values())) == expected and frames == expected * target, "incomplete worlds")
    return dict(sha256=files, id=capture["id"], directory=folder.name, mode=capture["mode"], complete=complete,
                clock=capture["clock"], lost=count, traceIssues=blocked, peakGC=peak, retained=frames,
                enabled=kernel["enabled"], unavailable=kernel["unavailable"],
                evidenceScope="Only enabled events are counted. Ready time and IRQ overlaps are lower bounds.",
                anomalousSamples=len({(r["world"], r["sample"]["stamp"]) for r in results}),
                events=results), important


def save(folder, out):
    report, keep = analyze(folder)
    if keep:
        with (folder / "frames.csv").open() as source, (out / (folder.name + ".window.csv")).open("x", newline="") as dest:
            out_csv = csv.writer(dest)
            header = source.readline().strip().split(",")
            out_csv.writerow(header)
            selected = [line.split(",") for line in map(str.strip, source)
                        if line and not line.startswith("frame,") and int(line.partition(",")[0]) in keep]
            out_csv.writerows(sorted(selected, key=lambda x: int(x[1])))
    with (out / (folder.name + ".json")).open("x", encoding="utf8") as result:
        result.write(json.dumps(report, indent=2))
    print(folder.name, report["peakGC"], report["lost"], report["anomalousSamples"],
          len({(x["world"], x["sample"]["stamp"]) for x in report["events"] if x["evidence"] == "runnable-wait"}), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folders", nargs="+", type=Path)
    parser.add_argument("--out", required=True, type=Path)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    for directory in args.folders:
        save(directory, args.out)

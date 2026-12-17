# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Correlate instrumented GC intervals with an xperf dumper CSV from the same run.

Pass the ETL session start (QPC ticks) and its frequency from trace metadata.
Times in the dump are relative microseconds. Keep the original ETL and lost
event counters. Candidate DPC/ISR overlaps alone cannot establish causality.
"""
import argparse
import csv
import json
import re
import struct
from pathlib import Path


def load_events(path, tid):
    switched, interrupts, points = [], [], []
    left = None
    spans = []
    with path.open(encoding="utf8", errors="replace") as stream:
        for values in csv.reader(stream, skipinitialspace=True):
            if len(values) < 4 or not values[1].strip().isdigit():
                continue
            kind, instant = values[0].strip(), int(values[1])
            if kind in ("T-Start", "T-End") and values[3].strip() == tid and "LuauFlowPerf" in values[2]:
                spans.append((kind, instant))
            if kind == "CSwitch" and len(values) > 9:
                if values[9].strip() == tid:
                    left = instant
                if values[3].strip() == tid and left is not None:
                    switched.append((left, instant))
                    left = None
            elif kind in ("DPC", "Interrupt"):
                interrupts.append((instant - int(values[2]), instant, int(values[3])))
            elif kind in ("PageFault", "HardFault") and values[3].strip() == tid:
                points.append((instant, kind))
            elif kind == "ReadyThread" and len(values) > 5 and values[5].strip() == tid:
                points.append((instant, kind))
    if len(spans) != 2 or [e[0] for e in spans] != ["T-Start", "T-End"]:
        raise ValueError("No unique ETW thread lifetime for workload")
    return switched, interrupts, points, spans[0][1], spans[1][1]


def overlap(events, start, end):
    # Merge nested interrupts before reporting the duration.
    duration = 0
    for a, b in sorted((a, b) for a, b in events if a < end and b > start):
        duration += max(0, min(end, b) - max(start, a))
        start = max(b, start)
    return round(duration, 2)


def metadata(folder):
    """Read only the known x64 xperf/QPC layout. Reject unverified sessions."""
    stats = (folder / "stats.log").read_text(encoding="utf8", errors="replace")
    for key in ("Buffers", "Events"):
        losses = re.findall(r"Total # Lost " + key + r"\s*:\s*(\d+)", stats)
        if losses != ["0"]:
            raise ValueError("Missing/ambiguous ETW loss counters or trace losses")
    if not re.search(r"Clock type\s*:\s*PerfCounter", stats) or not re.search(
            r"Native Pointer Size\s*:\s*8 ", stats):
        raise ValueError("Unsupported ETL clock or header")
    with (folder / "kernel.etl").open("rb") as stream:
        header = stream.read(368)
    start = struct.unpack_from("<Q", header, 88)[0]
    frequency = struct.unpack_from("<Q", header, 360)[0]
    bracket = json.loads((folder / "bracket.json").read_text(encoding="utf-8-sig"))
    if not (frequency == bracket["frequency"] > 0 and
            0 < start < bracket["start"] < bracket["winEnd"] <= bracket["end"]):
        raise ValueError("ETL origin/frequency inconsistent with capture")
    return start, frequency, bracket


def host_window(guest, clock, bracket, origin):
    """Clock overlap alone cannot associate a guest VP with a Windows LP."""
    from CaptureGCTrace import alignment
    sync = alignment(guest["exchanges"])
    if sync != clock or "anchors" not in sync:
        return {"quality": "clock-unavailable"}
    (g0, d0, _), _, (g1, d1, _) = sync["anchors"]
    kernel = guest["kernel"]
    first, last = kernel["start"], kernel["end"]
    if not (first <= g0 < g1 <= last):
        return {"quality": "clock-out-of-range"}
    left = bracket["winEnd"] * 1e9 / bracket["frequency"]
    right = bracket["end"] * 1e9 / bracket["frequency"]
    if not all(left <= p[1] <= p[4] <= right for p in guest["exchanges"]):
        return {"quality": "different-session"}
    return dict(quality="aligned" if sync["precise"] else "coarse",
                errorNs=sync["errorNs"], driftPPM=sync["driftPPM"],
                relativeUs=[g0 / 1000 + d0 / 1000 - origin, g1 / 1000 + d1 / 1000 - origin],
                vpAttribution="unavailable: no partition + VP scheduling evidence")


def guest_windows(folder, guest, bracket, origin):
    """Convert anomaly brackets for navigation, never for VP attribution."""
    from AnalyzeGCTrace import analyze
    report, _ = analyze(folder)
    clock = report["clock"]
    bounds = host_window(guest, clock, bracket, origin)
    if "relativeUs" not in bounds or not report["complete"]:
        return dict(quality="insufficient", clock=bounds)
    (t0, delta, _), _, (t1, _, _) = clock["anchors"]

    def convert(t):
        return (t + delta + (t - t0) * clock["driftPPM"] / 1e6) / 1000 - origin

    bounds["guestIntervals"] = [
        dict(frame=r["frame"], world=r["world"], which=r["source"],
             startUs=convert(r["start"]), endUs=convert(r["end"]))
        for r in report["events"] if t0 <= r["start"] <= r["end"] <= t1]
    return bounds


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frames", type=Path)
    parser.add_argument("events", type=Path, nargs="?")
    parser.add_argument("--start-qpc", type=int)
    parser.add_argument("--frequency", type=int)
    parser.add_argument("--lost", type=int)
    args = parser.parse_args()
    bracket = None
    if args.frames.is_dir():
        folder = args.frames
        args.start_qpc, args.frequency, bracket = metadata(folder)
        args.lost = 0
        args.frames = folder / "sample.csv"
        args.events = folder / "events.csv"
    if args.lost != 0 or not args.start_qpc or not args.frequency or args.frequency <= 0 or not args.events:
        parser.error("Require a complete trace and valid QPC frequency")
    with args.frames.open() as stream:
        frames = [r for r in csv.DictReader(stream) if int(r["gcTid"])]
    if len({r["gcTid"] for r in frames}) != 1:
        parser.error("Need one instrumented thread")
    switches, interrupts, points, born, died = load_events(args.events, frames[0]["gcTid"])
    origin = args.start_qpc * 1e6 / args.frequency
    if not all(born <= int(f["gcStart"]) / 1000 - origin <= int(f["gcEnd"]) / 1000 - origin <= died
               for f in frames):
        parser.error("Samples outside ETW thread lifetime")
    if bracket:
        guest_path = folder / "guest/multi-1/capture.json"
        if guest_path.exists():
            guest = json.loads(guest_path.read_text())
            print(json.dumps(guest_windows(guest_path.parent, guest, bracket, origin)))
    for index, row in enumerate(sorted(frames, key=lambda r: -int(r["gc"]))):
        if index >= 20 and int(row["gc"]) < 100000:
            break
        start, end = (int(row[k]) / 1000 - origin for k in ("gcStart", "gcEnd"))
        elapsed = int(row["gc"]) / 1000
        # Conservative interior, including xperf microsecond rounding.
        start, end = end - elapsed + 1, start + elapsed - 1
        if start >= end:
            print(row["frame"], "GCns", row["gc"], "insufficient timestamp resolution")
            continue
        cores = {int(row["gcCore0"]), int(row["gcCore1"])}
        print(row["frame"], "relativeUs", round(start, 2), "GCns", row["gc"], "cycles", row["gcCpu"],
              "offCpuUs", overlap(switches, start, end), "endpointCoreInterruptUs",
              overlap(((a, b) for a, b, core in interrupts if core in cores), start, end),
              "events", [kind for t, kind in points if start <= t < end])


if __name__ == "__main__":
    main()

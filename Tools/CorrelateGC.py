# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Correlate instrumented GC intervals with an xperf dumper CSV from the same run.

Pass the ETL session start (QPC ticks) and its frequency from trace metadata.
Times in the dump are relative microseconds. Keep the original ETL and lost
event counters. Candidate DPC/ISR overlaps alone cannot establish causality.
"""
import argparse
import csv
from pathlib import Path


def load_events(path, tid):
    switched, interrupts, points = [], [], []
    left = None
    with path.open(encoding="utf8", errors="replace") as stream:
        for values in csv.reader(stream, skipinitialspace=True):
            if len(values) < 4 or not values[1].strip().isdigit():
                continue
            kind, instant = values[0].strip(), int(values[1])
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
    return switched, interrupts, points


def overlap(events, start, end):
    # Merge nested interrupts before reporting the duration.
    duration = 0
    for a, b in sorted((a, b) for a, b in events if a < end and b > start):
        duration += max(0, min(end, b) - max(start, a))
        start = max(b, start)
    return round(duration, 2)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frames", type=Path)
    parser.add_argument("events", type=Path)
    parser.add_argument("--start-qpc", type=int, required=True)
    parser.add_argument("--frequency", type=int, required=True)
    parser.add_argument("--lost", type=int, required=True)
    args = parser.parse_args()
    if args.lost or args.frequency <= 0:
        parser.error("Require a complete trace and valid QPC frequency")
    with args.frames.open() as stream:
        frames = [r for r in csv.DictReader(stream) if int(r["gcTid"])]
    if len({r["gcTid"] for r in frames}) != 1:
        parser.error("Need one instrumented thread")
    switches, interrupts, points = load_events(args.events, frames[0]["gcTid"])
    origin = args.start_qpc * 1e6 / args.frequency
    for row in sorted(frames, key=lambda r: -int(r["gc"]))[:20]:
        start, end = (int(row[k]) / 1000 - origin for k in ("gcStart", "gcEnd"))
        cores = {int(row["gcCore0"]), int(row["gcCore1"])}
        print(row["frame"], "relativeUs", round(start, 2), "GCns", row["gc"], "cycles", row["gcCpu"],
              "offCpuUs", overlap(switches, start, end), "endpointCoreInterruptUs",
              overlap(((a, b) for a, b, core in interrupts if core in cores), start, end),
              "events", [kind for t, kind in points if start <= t < end])


if __name__ == "__main__":
    main()

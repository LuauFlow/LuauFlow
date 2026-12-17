# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Capture a WSL benchmark in an isolated tracefs instance from Windows.

Only the --kernel helper runs with tracefs privileges. It takes a numeric TID
and uses stdout for data. Workloads run under the normal distribution user.
No global trace options, mounts, affinity or scheduling policies are changed.
"""
import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import uuid


EVENTS = {
    "sched:sched_switch": "prev_pid == {0} || next_pid == {0}",
    "sched:sched_wakeup": "pid == {0}",
    "sched:sched_wakeup_new": "pid == {0}",
    "sched:sched_migrate_task": "pid == {0}",
}
for group, names in (
    ("irq", "irq_handler_entry irq_handler_exit softirq_entry softirq_exit"),
    ("irq_vectors", "local_timer_entry local_timer_exit"),
    ("exceptions", "page_fault_user"),
    ("vmscan", "mm_vmscan_direct_reclaim_begin mm_vmscan_direct_reclaim_end"),
    ("hyperv", "hyperv_send_ipi_one hyperv_send_ipi_mask vmbus_on_event"),
):
    for name in names.split():
        EVENTS[f"{group}:{name}"] = "common_pid == {0}"


def kernel(tid, token):
    if tid < 1 or not Path(f"/proc/{tid}").exists():
        raise ValueError("Invalid target TID")
    if not re.fullmatch("lf[0-9a-f]{12}", token):
        raise ValueError("Invalid handshake token")
    path = Path("/sys/kernel/tracing/instances") / ("luauflow-" + uuid.uuid4().hex)
    enabled, unavailable = [], {}
    path.mkdir()
    try:
        toggle = path / "tracing_on"
        toggle.write_text("0")
        (path / "trace_clock").write_text("mono")
        (path / "buffer_size_kb").write_text("12288")
        # A distribution can run in a PID namespace. Resolve the task in
        # kernel tracepoint IDs before exec using a one-use comm handshake.
        sched = path / "events/sched/sched_switch"
        (sched / "filter").write_text(f'prev_comm == "{token}"')
        (sched / "enable").write_text("1")
        toggle.write_text("1")
        print("identify", flush=True)
        if sys.stdin.readline().strip() != "lookup":
            return
        toggle.write_text("0")
        marker = (path / "trace").read_text()
        found = set(re.findall(rf"prev_comm={token} prev_pid=(\d+)", marker))
        if len(found) != 1:
            raise RuntimeError(f"Cannot resolve unique kernel TID: {marker[:1200]}")
        trace_tid = int(found.pop())
        (sched / "enable").write_text("0")
        (path / "trace").write_text("\n")
        for name, template in EVENTS.items():
            event = path / "events" / name.replace(":", "/")
            try:
                (event / "filter").write_text(template.format(trace_tid))
                (event / "enable").write_text("1")
                enabled.append(name)
            except OSError as exc:
                unavailable[name] = str(exc)
        if "sched:sched_switch" not in enabled:
            raise RuntimeError(unavailable)
        toggle.write_text("1")
        begin = time.monotonic_ns()
        print("ready", flush=True)
        if sys.stdin.readline().strip() != "stop":
            return
        end = time.monotonic_ns()
        toggle.write_text("0")
        buffers = {}
        for file in (path / "per_cpu").glob("cpu*/stats"):
            stats = dict(s.strip().split(":", 1) for s in file.read_text().splitlines() if ":" in s)
            buffers[file.parent.name] = {k: int(stats[k]) for k in
                                         ("overrun", "commit overrun", "dropped events", "entries")}
        print(json.dumps(dict(tid=tid, traceTid=trace_tid, token=token, start=begin, end=end, enabled=enabled, unavailable=unavailable,
                              clock=(path / "trace_clock").read_text().strip(), buffers=buffers)), flush=True)
        with (path / "trace").open("rb") as source:
            shutil.copyfileobj(source, sys.stdout.buffer)
    finally:
        try:
            (path / "tracing_on").write_text("0")
        finally:
            path.rmdir()


def relay(args):
    if os.getuid() == 0:
        raise RuntimeError("The measurement process must be unprivileged")
    # Wait for trace filters before exec. This process keeps serving clock
    # exchanges before, during and after measurement, outside the target TID.
    script = ("import os,sys,ctypes;os.read(0,1)==b'i' or sys.exit(1);"
              "ctypes.CDLL(None).prctl(15,sys.argv[1].encode(),0,0,0)==0 or sys.exit(2);"
              "os.read(0,1)==b'1' or sys.exit(1);os.execv(sys.argv[2],sys.argv[2:])")
    # Keep /mnt writes out of the traced interval, including the final CSV dump.
    with tempfile.TemporaryFile(dir="/tmp") as output, tempfile.TemporaryFile(dir="/tmp") as errors:
        child = subprocess.Popen([sys.executable, "-I", "-c", script, *args[1:]], stdin=subprocess.PIPE,
                                 stdout=output, stderr=errors)
        try:
            print(child.pid, flush=True)
            for line in sys.stdin:
                received = time.monotonic_ns()
                if line.strip() == "identify":
                    child.stdin.write(b"i")
                    child.stdin.flush()
                    for _ in range(100):
                        if Path(f"/proc/{child.pid}/comm").read_text().strip() == args[1]:
                            break
                        time.sleep(.002)
                    time.sleep(.01)
                elif line.strip() == "start":
                    child.stdin.write(b"1")
                    child.stdin.close()
                elif line.strip() == "end":
                    break
                rc = child.poll()
                print(received, time.monotonic_ns(), rc, flush=True)
        finally:
            if child.poll() is None:
                child.terminate()
            child.wait()
        for store, name in ((output, "frames.csv"), (errors, "stderr.txt")):
            store.seek(0)
            with open(args[0] + "/" + name, "xb") as exported:
                shutil.copyfileobj(store, exported)


def alignment(points):
    """Estimate guest monotonic -> host perf_counter_ns, with interval bounds."""
    anchors = []
    for phase in ("before", "during", "after"):
        eligible = [p for p in points if p[0] == phase]
        if not eligible:
            return dict(precise=False, reason="missing clock phase")
        # Host sends at h0 and receives at h1, guest reads at g0 and g1.
        choices = [(h1 - h0 - (g1 - g0), (g0 + g1)//2, (h0 + h1 - g0 - g1)//2)
                   for _, h0, g0, g1, h1 in eligible if h1 - h0 >= g1 - g0 >= 0]
        if not choices:
            return dict(precise=False, reason="invalid clock measurements")
        rtt, stamp, offset = min(choices)
        anchors.append([stamp, offset, (rtt + 1)//2])
    (t0, delta0, _), (tm, middle, _), (t1, delta1, _) = anchors
    if not t0 < tm < t1:
        return dict(precise=False, reason="clock discontinuity")
    slope = (delta1 - delta0) / (t1 - t0)
    residual = abs(middle - (delta0 + slope * (tm - t0)))
    error = max(p[2] for p in anchors) + residual
    return dict(anchors=anchors, driftPPM=slope * 1e6, errorNs=error, precise=error <= 50000)


def capture(folder, distro, exe, mode, seconds, frames, level):
    script = Path(__file__).resolve().relative_to(Path.cwd()).as_posix()
    folder.mkdir(parents=True)
    path = folder.resolve().relative_to(Path.cwd()).as_posix()
    base = ["wsl.exe", "-d", distro]
    python = ["--exec", "python3", "-I", "-u", script]
    target = [exe, mode, "0", "2000" if mode == "active" else "0", "600",
              str(seconds if mode == "control" else frames), "0", "0", "1024" if mode == "pressure" else "0",
              str(level), "1", "0"]
    sync = []
    with contextlib.ExitStack() as stack:
        def pipe(cmd):
            process = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            stack.callback(process.wait)
            stack.callback(process.stdin.close)
            return process

        token = "lf" + uuid.uuid4().hex[:12]
        guest = pipe(base + python + ["--relay", path, token, *target])
        tid = int(guest.stdout.readline())
        trace = pipe(base + ["-u", "root"] + python + ["--kernel", str(tid), token])
        if trace.stdout.readline().strip() != b"identify":
            raise RuntimeError("Cannot start kernel TID discovery")
        guest.stdin.write(b"identify\n")
        guest.stdin.flush()
        guest.stdout.readline()
        trace.stdin.write(b"lookup\n")
        trace.stdin.flush()
        if trace.stdout.readline().strip() != b"ready":
            raise RuntimeError("No tracefs instance available")

        def ping(phase, cmd=b"ping\n"):
            h0 = time.perf_counter_ns()
            guest.stdin.write(cmd)
            guest.stdin.flush()
            data = guest.stdout.readline()
            h1 = time.perf_counter_ns()
            g0, g1, rc = data.split()
            sync.append([phase, h0, int(g0), int(g1), h1])
            return rc

        for _ in range(48):
            ping("before")
        ping("launch", b"start\n")
        while True:
            rc = ping("during")
            if rc != b"None":
                sync[-1][0] = "finished"
                break
            time.sleep(.025)
        for _ in range(48):
            ping("after")
        trace.stdin.write(b"stop\n")
        trace.stdin.flush()
        meta = json.loads(trace.stdout.readline())
        guest.stdin.write(b"end\n")
        guest.stdin.flush()
        with (folder / "events.txt").open("xb") as out:
            shutil.copyfileobj(trace.stdout, out)
        result = dict(id=uuid.uuid4().hex, target=target, level=level, mode=mode, diagnostic=True,
                      clock=alignment(sync), exchanges=sync, kernel=meta, exit=int(rc),
                      traceExit=trace.wait(), relayExit=guest.wait())
        result["sha256"] = {}
        for name in ("frames.csv", "events.txt", "stderr.txt"):
            with (folder / name).open("rb") as stream:
                result["sha256"][name] = hashlib.file_digest(stream, "sha256").hexdigest()
        (folder / "capture.json").write_text(json.dumps(result, indent=2), encoding="utf8")
        if not sum(stats["entries"] for stats in meta["buffers"].values()):
            raise RuntimeError("Empty trace")
        if result["exit"] or result["traceExit"] or result["relayExit"]:
            raise RuntimeError("Failed capture")
        print(folder, "tid", tid, "max clock error ns", result["clock"].get("errorNs"), flush=True)


def main():
    if sys.argv[1:2] == ["--kernel"]:
        return kernel(int(sys.argv[2]), sys.argv[3])
    if sys.argv[1:2] == ["--relay"]:
        return relay(sys.argv[2:])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--distro", default="Debian")
    parser.add_argument("--exe", required=True, help="Absolute guest path to LuauFlowPerf")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--mode", choices=["multi", "pressure", "active", "control"], required=True)
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--frames", type=int, default=36000)
    parser.add_argument("--detail", action="store_true")
    args = parser.parse_args()
    if min(args.rounds, args.frames, args.seconds) <= 0:
        parser.error("Positive run length required")
    for k in range(args.rounds):
        capture(args.out / f"{args.mode}-{k+1}", args.distro, args.exe, args.mode, args.seconds,
                args.frames, 1 if args.detail else 2)


if __name__ == "__main__":
    main()

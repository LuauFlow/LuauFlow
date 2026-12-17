# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Freeze a self-contained benchmark and record default, quiet execution conditions."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import platform
import shutil
import re
import subprocess
import sys
import time

from GCMatrix import check, sha

ROOT = Path(__file__).resolve().parents[1]
WINDOWS = sys.platform == "win32"
BINARY = "LuauFlowPerf.exe" if WINDOWS else "LuauFlowPerf"
LIBRARY = "luauflow.dll" if WINDOWS else "libluauflow.so"
FILES = ("GCMatrix.py", "GCRelease.py", "RunPerformance.py", "RunGCMatrix.py", "GCEnvironment.py", "RunGCDiagnostics.py")


def files(root):
    contents = [root / BINARY, root / LIBRARY] + [root / "Tools" / f for f in FILES]
    for tree in ("Scripts", "Protocols"):
        contents.extend(p for p in (root / tree).rglob("*") if p.is_file())
    return {p.relative_to(root).as_posix(): sha(p) for p in sorted(contents)}


def pack(build, target):
    target.mkdir(parents=True)
    for f in (BINARY, LIBRARY):
        shutil.copy2(build / f, target / f)
    for sub in ("Scripts", "Protocols"):
        shutil.copytree(ROOT / sub, target / sub)
    (target / "Tools").mkdir()
    for item in FILES:
        shutil.copy2(ROOT / "Tools" / item, target / "Tools" / item)
    snapshot = files(target)
    for name, digest in snapshot.items():
        check(sha((build if name in (BINARY, LIBRARY) else ROOT) / name) == digest,
              "packaging changed " + name)
    (target / "bundle.json").write_text(json.dumps(snapshot, indent=2), encoding="utf8")
    return verify(target)


def verify(target):
    inventory = json.loads((target / "bundle.json").read_text(encoding="utf8"))
    check(inventory == files(target), "benchmark bundle changed")
    return sha(target / "bundle.json")


def text(path):
    try:
        return Path(path).read_text(encoding="utf8").strip()
    except OSError:
        return None


def command(*args):
    return subprocess.check_output(args, text=True, encoding="utf8", errors="replace").strip()


def sample():
    if WINDOWS:
        idle, kernel, user = (ctypes.c_uint64() for _ in range(3))
        if not ctypes.windll.kernel32.GetSystemTimes(*map(ctypes.byref, (idle, kernel, user))):
            raise OSError("GetSystemTimes")
        return idle.value, kernel.value + user.value
    fields = list(map(int, text("/proc/stat").splitlines()[0].split()[1:9]))
    return fields[3], sum(fields)  # count iowait as busy, do not double count guest time


def environment():
    result = dict(platform=platform.platform(), uname=list(platform.uname()), cpus=os.cpu_count(),
                  python=sys.version, pythonExe=sys.executable)
    if WINDOWS:
        kernel = ctypes.windll.kernel32
        kernel.GetCurrentProcess.restype = ctypes.c_void_p
        proc = ctypes.c_void_p(kernel.GetCurrentProcess())
        mask, allowed = ctypes.c_size_t(), ctypes.c_size_t()
        if not kernel.GetProcessAffinityMask(proc, ctypes.byref(mask), ctypes.byref(allowed)):
            raise OSError("GetProcessAffinityMask")
        machine = command("pwsh", "-NoProfile", "-Command",
                          "$os=Get-CimInstance Win32_OperatingSystem; $cpu=Get-CimInstance Win32_Processor;"
                          "@{cpu=$cpu.Name; cores=$cpu.NumberOfCores; memoryKiB=$os.TotalVisibleMemorySize;"
                          "freeKiB=$os.FreePhysicalMemory; swapKiB=$os.SizeStoredInPagingFiles;"
                          "virt=(Get-CimInstance Win32_ComputerSystem).HypervisorPresent;"
                          "power=(powercfg /getactivescheme)}|ConvertTo-Json -Compress")
        priority = kernel.GetPriorityClass(proc)
        result.update(json.loads(machine), affinity=mask.value, allowed=allowed.value, priority=priority,
                      defaultScheduling=priority == 0x20 and mask.value == allowed.value != 0)
    else:
        affinity = sorted(os.sched_getaffinity(0))
        cpu = next(x for x in text("/proc/cpuinfo").splitlines() if x.startswith("model name"))
        info = [s for s in text("/proc/meminfo").splitlines() if s.startswith(("Mem", "Swap"))]
        group = next((s[3:] for s in text("/proc/self/cgroup").splitlines() if s.startswith("0::")), "/")
        base = Path("/sys/fs/cgroup") / group.lstrip("/")
        result.update(cpu=cpu, affinity=affinity, meminfo=info, scheduler=os.sched_getscheduler(0),
                      nice=os.nice(0), clocksource=text("/sys/devices/system/clocksource/clocksource0/current_clocksource"),
                      cgroup=group, limits={p: text(base / p) for p in
                                          ("cpuset.cpus.effective", "cpu.max", "memory.max", "memory.swap.max")},
                      pressure=text("/proc/pressure/cpu"), hypervisor="WSL2" if "wsl2" in platform.release().lower() else None,
                      defaultScheduling=os.sched_getscheduler(0) == os.SCHED_OTHER and os.nice(0) == 0
                      and len(affinity) == os.cpu_count())
    return result


def launcher_conflict(name, command_line):
    if name == "dotnet":
        return bool(re.search(r"(?i)(?:LuauFlow\.Validation|UnrealBuildTool|vstest\.console)\.dll\b"
                              r"|\bdotnet(?:\.exe)?[\s\"]+?(?:build|test|run)\b.*luauflow", command_line))
    if name.startswith("python"):
        return bool(re.search(r"(?i)(?:RunPerformance|RunHostTests|RunUnityValidation|RunGCDiagnostics|"
                              r"CaptureGCTrace|RunCoreTests)\.py\b", command_line))
    return False


def conflicts():
    # Save executable names and PIDs only, not user command lines.
    if WINDOWS:
        # Match managed workloads by their entry assembly. Query arguments only
        # for generic launchers. Never include arguments in the environment log.
        rows = command("pwsh", "-NoProfile", "-Command",
                       "$ErrorActionPreference='Stop'; $all=Get-Process | Select-Object Name,Id;"
                       "$generic=Get-CimInstance Win32_Process -Filter \"Name='dotnet.exe' OR Name LIKE 'python%'\""
                       " | Select-Object ProcessId,CommandLine;"
                       "@{all=$all;generic=@($generic)}|ConvertTo-Json -Depth 3 -Compress")
        data = json.loads(rows)
        commands = {item["ProcessId"]: item["CommandLine"] or "" for item in data["generic"]}
        processes = ((r["Name"].lower(), r["Id"], commands.get(r["Id"], "")) for r in data["all"])
    else:
        def entries():
            for p in Path("/proc").glob("[0-9]*"):
                name = (text(p / "comm") or "").lower()
                args = ""
                if name.startswith(("python", "dotnet")):
                    try:
                        args = p.joinpath("cmdline").read_bytes().decode(errors="replace").replace("\0", " ")
                    except OSError:
                        pass
                yield name, int(p.name), args
        processes = entries()
    targets = ("luauflowperf", "luauflowtests", "unrealeditor", "livecodingconso", "unity", "cmake",
               "ctest", "ninja", "unrealbuildtool", "luauflow.valida", "dotnet-vstest", "msbuild", "vstest.console",
               "luauflowue", "shadercompilewo", "unityshadercomp")
    return [(name, pid) for name, pid, args in processes if name in targets or launcher_conflict(name, args) or name.startswith(
        ("unrealeditor", "luauflowperf", "luauflow.valida", "livecodingconso", "shadercompilewo", "unityshadercomp"))]


def busy(first, last):
    idle, total = (b-a for a, b in zip(first, last))
    check(0 <= idle <= total and total > 0, "invalid system CPU accounting")
    return (total - idle) / total


def observe(seconds=60):
    machine = environment()
    samples = []
    start = time.monotonic()
    wall = time.time()
    hits = []
    while True:
        now = time.monotonic()
        samples.append([now - start, *sample()])
        if len(samples) % 5 == 1 or now - start >= seconds:
            hits.extend(conflicts())
        if now - start >= seconds:
            break
        time.sleep(1)
    utilization = busy(samples[0][1:], samples[-1][1:])
    return dict(machine=machine, samples=samples, startUTC=wall, endUTC=time.time(),
                cpuBusy=utilization, conflicts=hits, seconds=samples[-1][0],
                quiet=utilization < .10 and not hits and machine["defaultScheduling"] and seconds >= 60)


def filesystem(path):
    if WINDOWS:
        return Path(path).anchor
    return command("stat", "-f", "-c", "%T", str(path))


def check_mount(path):
    location = Path(path).resolve()
    kind = filesystem(location)
    if not WINDOWS and "wsl2" in platform.release().lower():
        check(kind == "ext2/ext3", "WSL release artifacts require a local ext4 filesystem")
    return kind


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--pack", type=Path)
    group.add_argument("--verify", type=Path)
    group.add_argument("--observe", type=Path)
    parser.add_argument("--build", type=Path, default=ROOT / "build")
    args = parser.parse_args()
    if args.observe:
        result = observe()
        with args.observe.open("x", encoding="utf8") as stream:
            json.dump(result, stream, indent=2)
        print(result["cpuBusy"], result["conflicts"], result["quiet"])
        return 0 if result["quiet"] else 1
    if args.pack:
        print(pack(args.build, args.pack))
    else:
        print(verify(args.verify))
    return 0


if __name__ == "__main__":
    sys.exit(main())

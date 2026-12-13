# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Release gates. Use an x64 VS developer shell on Windows, or the native toolchain on Linux."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import uuid
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]


def run(*args):
    subprocess.run([str(x) for x in args], cwd=ROOT, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=ROOT/"build")
    parser.add_argument("--godot", action="store_true")
    parser.add_argument("--cmake-arg", action="append", default=[])
    args = parser.parse_args()
    build = args.build.resolve()
    run("cmake", "-S", ROOT, "-B", build, "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=ON", *args.cmake_arg)
    run("cmake", "--build", build, "--parallel", "6", "--config", "Release")
    run("ctest", "--test-dir", build, "-C", "Release", "--output-on-failure", "--no-tests=error")
    library = "luauflow.dll" if os.name == "nt" else "libluauflow.so"
    dll = build/library if (build/library).exists() else build/"Release"/library
    run(sys.executable, "Tools/CheckCExports.py", dll)
    for lib in ("Protocol","Runtime","Object","ECS"):
        results = build / "ValidationReports" / (lib + "-" + uuid.uuid4().hex)
        run("dotnet", "test", f"csharp/LuauFlow.{lib}.Tests", "-c", "Release", f"-p:HostBuildDir={build}",
            "--results-directory", results, "--logger", "trx;LogFileName=host.trx")
        stats = ET.parse(results/"host.trx").find(".//{*}Counters")
        if stats is None or int(stats.attrib["executed"]) < 1 or int(stats.attrib["failed"]) != 0:
            raise RuntimeError(f"Incomplete managed tests ({results})")
    run("dotnet", "build", "csharp/LuauFlow.Validation", "-c", "Release", f"-p:HostBuildDir={build}")
    run("dotnet", "csharp/LuauFlow.Validation/bin/Release/net8.0/LuauFlow.Validation.dll")
    if args.godot:
        run(sys.executable, "Tools/SyncToGodot.py", "--build", build, "--copy", "--clean")
        run("dotnet", "build", ROOT.parent/"LuauFlowWorkspace/LuauFlowGodot/LuauFlow.Godot.csproj", "-c", "Release")


if __name__ == "__main__":
    main()

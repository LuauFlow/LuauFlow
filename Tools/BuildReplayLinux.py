#!/usr/bin/env python3
# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Build the Release replay CLI on Linux without CMake."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "build-linux"


def run(command):
    subprocess.run(command, check=True)


def git(source, *arguments):
    return subprocess.check_output(
        ["git", "--no-optional-locks", "-C", str(source),
         "-c", "core.filemode=false", *arguments], text=True
    ).strip()


def find_luau(source_arg, lock):
    cached = ROOT / ".cache" / f"luau-{lock['tag']}"
    source = source_arg or os.environ.get("LUAUFLOW_LUAU_SOURCE_DIR")
    if source:
        source = Path(source).resolve()
    elif cached.is_dir():
        source = cached
    else:
        source = OUTPUT / f"luau-{lock['tag']}"
        if not source.exists():
            run(["git", "clone", "--no-checkout", lock["repo"], str(source)])
            run(["git", "-C", str(source), "checkout", "--detach", lock["commit"]])
    if (git(source, "rev-parse", "--verify", "HEAD") != lock["commit"] or
            git(source, "status", "--porcelain=v1", "--untracked-files=all")):
        raise ValueError(f"Luau requires a clean checkout at {lock['commit']}: {source}")
    return source


def target_sources(filename, declaration, target, root):
    """Read the simple, explicit source lists in the two pinned CMake projects."""
    content = filename.read_text(encoding="utf-8")
    match = re.search(
        rf"(?m)^{declaration}\(\s*{re.escape(target)}\s+([^)]*)\)", content
    )
    if not match:
        raise ValueError(f"Missing source list for {target} in {filename}")
    sources = [root / name for name in match[1].split() if name.endswith(".cpp")]
    if not sources or any(not item.is_file() for item in sources):
        raise ValueError(f"Invalid source list for {target} in {filename}")
    return sources


def includes(*paths):
    return [f"-I{path}" for path in paths]


def build(args, source, matrix):
    linux = matrix["linux"]
    core_includes = includes(ROOT / "include")
    common_includes = includes(source / "Common/include")
    vm_includes = includes(source / "VM/include", source / "Common/include")
    bridge_includes = includes(
        ROOT / "thirdparty", source / "Compiler/include", source / "Ast/include",
        source / "Bytecode/include", source / "CodeGen/include",
    )
    vm_definition = [f"-D{matrix['vm_definition']}"]
    release = ["-std=c++20", "-O3", "-DNDEBUG", "-fPIC", linux["no_lto"]]
    upstream = [linux["thirdparty_exceptions"]]
    warnings = ["-Wall", "-Wimplicit-fallthrough", "-Wsign-compare",
                "-Wno-unused", "-Wno-maybe-uninitialized"]
    core_options = linux["core_options"]
    groups = {
        "Luau.Common": common_includes,
        "Luau.Ast": common_includes + warnings,
        "Luau.Bytecode": common_includes,
        "Luau.Compiler": includes(source / "Ast/include", source / "Bytecode/include") + common_includes,
        "Luau.CodeGen": vm_includes + includes(source / "VM/src") + warnings + vm_definition,
        "Luau.VM": common_includes + warnings + vm_definition,
    }
    if matrix["upstream_api_linkage"] != "C++" or matrix["codegen_definition"] != "NDEBUG":
        raise ValueError("The Luau build matrix has incompatible API linkage or CodeGen definitions")

    commands = []
    objects = []

    def add_sources(target, sources, options):
        directory = OUTPUT / "objects" / target
        directory.mkdir(parents=True, exist_ok=True)
        for cpp in sources:
            obj = directory / f"{cpp.stem}.o"
            objects.append(str(obj))
            commands.append([args.cxx, *release, *options, "-c", str(cpp), "-o", str(obj)])

    for target in matrix["archives"]:
        if target == "LuauFlowThirdPartyBridge":
            add_sources(target, target_sources(ROOT / "CMakeLists.txt", "add_library", target, ROOT),
                        upstream + vm_definition + vm_includes + bridge_includes)
        else:
            module = target.removeprefix("Luau.")
            add_sources(target, target_sources(source / "Sources.cmake", "target_sources", target, source),
                        upstream + includes(source / module / "include") + groups[target])
    for target, declaration in (("LuauFlowCore", "add_library"), ("LuauFlowReplayFixture", "add_library"),
                                ("LuauFlowReplay", "add_executable")):
        options = core_options + core_includes
        if target == "LuauFlowCore":
            options += vm_definition + vm_includes + includes(ROOT / "thirdparty")
        add_sources(target, target_sources(ROOT / "CMakeLists.txt", declaration, target, ROOT), options)

    print(f"Compiling {len(objects)} source files with {args.jobs} workers", flush=True)
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        list(pool.map(run, commands))
    executable = OUTPUT / "LuauFlowReplay"
    temporary = OUTPUT / "LuauFlowReplay.link"
    run([args.cxx, linux["no_lto"], "-pthread", *objects, "-o", str(temporary)])
    temporary.replace(executable)
    print(executable)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--luau-source", help="Clean pinned Luau Git checkout")
    parser.add_argument("--cxx", default="g++", help="GNU C++ compiler (default: g++)")
    parser.add_argument("--jobs", type=int, default=min(os.cpu_count() or 1, 4))
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    try:
        lock = json.loads((ROOT / "Tools/luau_version.json").read_text(encoding="utf-8"))
        matrix = lock["build"]
        if sys.platform != "linux" or platform.machine() not in matrix["linux"]["architectures"]:
            raise ValueError("BuildReplayLinux.py requires a supported Linux architecture")
        OUTPUT.mkdir(parents=True, exist_ok=True)
        build(args, find_luau(args.luau_source, lock), matrix)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"BuildReplayLinux: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

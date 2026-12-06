# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Build and install the pinned Luau static libraries using LuauFlow's CMake targets."""

import argparse
from functools import cache
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]


@cache
def find_visual_studio_tools():
    vswhere = shutil.which("vswhere.exe")
    if not vswhere:
        for variable in ("ProgramFiles(x86)", "ProgramFiles"):
            if program_files := os.environ.get(variable):
                candidate = Path(program_files) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
                if candidate.is_file():
                    vswhere = str(candidate)
                    break
    if not vswhere:
        return None

    result = subprocess.run(
        [
            vswhere, "-latest", "-products", "*", "-requires",
            "Microsoft.VisualStudio.Component.VC.CMake.Project",
            "-property", "installationPath", "-utf8",
        ],
        check=True, capture_output=True, encoding="utf-8",
    )
    installation = result.stdout.strip()
    if installation:
        return Path(installation) / "Common7/IDE/CommonExtensions/Microsoft/CMake"
    return None


def find_tool(name, visual_studio_path):
    if tool := shutil.which(name):
        return tool
    if sys.platform == "win32":
        if visual_studio_tools := find_visual_studio_tools():
            candidate = visual_studio_tools / visual_studio_path
            if candidate.is_file():
                return str(candidate)
    return None


def read_build_matrix(build_dir):
    cache = Path(build_dir) / "CMakeCache.txt"
    for line in cache.read_text(encoding="utf-8").splitlines():
        key, _, matrix = line.partition("=")
        if key == "LUAUFLOW_BUILD_MATRIX:INTERNAL" and matrix in ("windows", "linux"):
            return matrix
    raise RuntimeError("CMake did not report a supported LuauFlow target build matrix.")


def build_luau(args, lock):
    windows_host = sys.platform == "win32"
    cmake = find_tool("cmake", "CMake/bin/cmake.exe")
    if cmake is None:
        raise RuntimeError("CMake was not found on PATH or in a Visual Studio CMake installation.")

    configure_options = ["-DBUILD_TESTING=OFF"]
    # A VS generator loads MSVC without needing an initialized developer shell.
    generator = os.environ.get("CMAKE_GENERATOR")
    visual_studio_generator = windows_host and (not generator or generator.startswith("Visual Studio"))
    if visual_studio_generator:
        configure_options.extend(["-A", lock["build"]["windows"]["architecture"]])
    else:
        # Ninja inherits its compiler target from the environment. CMake checks it before building.
        ninja = find_tool("ninja", "Ninja/ninja.exe")
        if not generator and ninja:
            generator = "Ninja"
            configure_options.extend(["-G", generator])
        if generator and generator.startswith("Ninja") and ninja:
            configure_options.append(f"-DCMAKE_MAKE_PROGRAM={ninja}")
        if not generator or "Multi-Config" not in generator:
            configure_options.append(f"-DCMAKE_BUILD_TYPE={args.config}")

    if args.source_dir is not None:
        configure_options.append(f"-DLUAUFLOW_LUAU_SOURCE_DIR={args.source_dir.resolve()}")

    cache = ROOT / ".cache"
    cache.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="build-luau-", dir=cache) as build_dir:
        subprocess.run([cmake, "-S", str(ROOT), "-B", build_dir, *configure_options], check=True)
        windows_target = read_build_matrix(build_dir) == "windows"
        output = args.output
        if output is None:
            platform = "Win64" if windows_target else "Linux"
            output = ROOT / "thirdparty" / "prebuilt" / platform
        output = output.resolve()
        subprocess.run(
            [cmake, "--build", build_dir, "--config", args.config, "--target", "LuauFlowThirdPartyBridge"],
            check=True,
        )
        subprocess.run(
            [
                cmake, "--install", build_dir, "--config", args.config, "--component",
                "LuauFlowThirdParty", "--prefix", str(output),
            ],
            check=True,
        )

    # Drop the archive installed by the old lock when updating an existing package.
    obsolete_archive = "Luau.CLI.lib.lib" if windows_target else "libLuau.CLI.lib.a"
    (output / "lib" / obsolete_archive).unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, help="Install directory (default: thirdparty/prebuilt/Win64 or Linux for the CMake target)")
    parser.add_argument("--config", default="Release", help="CMake build configuration (default: Release)")
    parser.add_argument("--source-dir", type=Path, help="Pinned Luau Git checkout (overrides the environment and local cache)")
    args = parser.parse_args()

    try:
        lock = json.loads((ROOT / "Tools" / "luau_version.json").read_text(encoding="utf-8"))
        print(f"Building Luau {lock['tag']} ({lock['commit']}) in {args.config}", flush=True)
        build_luau(args, lock)
    except subprocess.CalledProcessError as error:
        print(f"BuildLuau: {Path(error.cmd[0]).name} exited with code {error.returncode}", file=sys.stderr)
        return error.returncode
    except (OSError, RuntimeError, ValueError) as error:
        print(f"BuildLuau: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Sync the engine-independent LuauFlow core into the LuauFlowCore UE plugin."""

import argparse
from contextlib import contextmanager
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from uuid import uuid4

from LuauFlowBufferGen import YamlSubset
from CompileScripts import COMPILER_NAME, compiler_candidates


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_PLUGIN = ROOT.parent / "LuauFlowWorkspace/LuauFlowUE/Plugins/LuauFlowCore"
PREBUILT_PATH = "Source/LuauThirdParty/Win64"
SYNC_DIRECTORIES = (
    ("include/luauflow", "Source/LuauFlowNative/Public/luauflow"),
    ("src", "Source/LuauFlowNative/Private/CoreSrc"),
    ("Scripts", "Scripts"),
)
BUNDLE_OUTPUT = {
    "cpp_dir": "Source/LuauFlowNative/Public/luauflow/generated",
    "luau_dir": "Scripts/Generated",
}


def managed_path(plugin, relative):
    path = plugin / relative
    if path.parent.resolve() != path.parent:
        raise ValueError(f"Sync destination has a linked parent directory: {path.parent}")
    return path


def remove_entry(path):
    if path.is_symlink():
        path.unlink()
    elif path.is_junction():
        # Removing the junction itself leaves the source directory intact.
        path.rmdir()
    elif path.is_dir():
        shutil.rmtree(path)
    else:
        path.unlink(missing_ok=True)


def create_junction(source, destination):
    # Expand quoted paths once, with delayed expansion disabled for paths containing '!'.
    env = dict(os.environ, LUAUFLOW_SYNC_SOURCE=str(source), LUAUFLOW_SYNC_LINK=str(destination))
    subprocess.run(
        'cmd.exe /d /v:off /c mklink /J "%LUAUFLOW_SYNC_LINK%" "%LUAUFLOW_SYNC_SOURCE%"',
        executable=os.environ.get("COMSPEC", "cmd.exe"),
        env=env,
        check=True,
    )


@contextmanager
def staging_directory(parent):
    directory = parent / f".luauflow-sync-{uuid4().hex}"
    # Use the final parent's inheritable ACL. A tempfile directory uses mode
    # 0o700, which would pass restrictive permissions to copied files on Windows.
    directory.mkdir()
    try:
        # UBT skips the staging directory while it contains temporary sources.
        (directory / ".ubtignore").touch()
        yield directory
    finally:
        remove_entry(directory)


def sync_directory(source, destination, junction=False):
    if junction and destination.is_junction() and destination.resolve() == source:
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    with staging_directory(destination.parent) as temporary:
        staged = temporary / destination.name
        if junction:
            create_junction(source, staged)
        else:
            shutil.copytree(source, staged)
        remove_entry(destination)
        staged.replace(destination)


def check_prebuilt(package, hint):
    lock = json.loads((ROOT / "Tools/luau_version.json").read_text(encoding="utf-8"))
    required = [f"lib/{archive}.lib" for archive in lock["build"]["archives"]]
    required.extend(f"include/{header}" for header in (
        "lua.h", "lualib.h", "luaconf.h", "luauflow_thirdparty_bridge.h",
    ))
    missing = [name for name in required if not (package / name).is_file()]
    if missing:
        raise ValueError(f"Incomplete Win64 Luau package at {package}: {', '.join(missing)}. {hint}")


def prepare_prebuilt(plugin, args):
    destination = managed_path(plugin, PREBUILT_PATH)
    hint = f'Run BuildLuau.py --output "{destination}" or use --build-luau.'
    if args.build_luau:
        destination.parent.mkdir(parents=True, exist_ok=True)
        with staging_directory(destination.parent) as temporary:
            package = temporary / "Win64"
            subprocess.run(
                [sys.executable, str(ROOT / "Tools/BuildLuau.py"), "--output", str(package)],
                check=True,
            )
            check_prebuilt(package, hint)
            remove_entry(destination)
            package.replace(destination)
    elif args.sync_luau_prebuilt:
        package = ROOT / "thirdparty/prebuilt/Win64"
        check_prebuilt(package, f'Run BuildLuau.py --output "{package}" first or use --build-luau.')
        sync_directory(package, destination)
    if args.bundle:
        check_prebuilt(destination, hint)


def bundle_schema_text(schema):
    source = schema.read_text(encoding="utf-8")
    document = YamlSubset(source).parse()
    output = {**document.get("output", {}), **BUNDLE_OUTPUT}
    block = "output:\n" + "\n".join(f"  {key}: {json.dumps(value)}" for key, value in output.items())
    if "output" in document:
        source, replacements = re.subn(r"""(?m)^(?:output|"output"|'output')[ \t]*:[^\n]*(?:\n +[^\n]*)*""",
                                       lambda _: block, source, count=1)
        if not replacements:
            raise ValueError(f"Expected a top-level output entry in {schema}")
        return source
    # The checked-in schemas use the generator's default output directories.
    return f"{source.rstrip()}\n\n{block}\n"


def sync_bundle_files(plugin, bundle_compiler):
    generator = managed_path(plugin, "Tools/LuauFlowBufferGen.py")
    compile_scripts = managed_path(plugin, "Tools/CompileScripts.py")
    compiler = managed_path(plugin, f"Tools/{COMPILER_NAME}")
    protocols = managed_path(plugin, "Protocols/Core.buffer.yaml").parent
    # Remove only bundle-owned files. Keeping copied schemas in checkout mode
    # would make the repository's two-root generator scan load duplicate modules.
    if bundle_compiler is None:
        generator.unlink(missing_ok=True)
        compile_scripts.unlink(missing_ok=True)
        compiler.unlink(missing_ok=True)
        for previous_schema in protocols.glob("Core*.buffer.yaml"):
            previous_schema.unlink()
        return

    generator.parent.mkdir(parents=True, exist_ok=True)
    protocols.mkdir(parents=True, exist_ok=True)
    tools = ((ROOT / "Tools" / generator.name, generator),
             (ROOT / "Tools" / compile_scripts.name, compile_scripts), (bundle_compiler, compiler))
    with staging_directory(generator.parent) as staging:
        for source, destination in tools:
            shutil.copy2(source, staging / destination.name)
        for _, destination in tools:
            (staging / destination.name).replace(destination)
    with staging_directory(protocols) as staging:
        for schema in sorted((ROOT / "Protocols").glob("Core*.buffer.yaml")):
            (staging / schema.name).write_text(bundle_schema_text(schema), encoding="utf-8", newline="\n")
        # Regenerate with the bundled paths so generated imports match UBT's headers.
        subprocess.run(
            [sys.executable, str(generator), "--scan", str(staging), "--targets", "cpp,luau"],
            check=True,
        )
        for previous_schema in protocols.glob("Core*.buffer.yaml"):
            previous_schema.unlink()
        for schema in staging.glob("Core*.buffer.yaml"):
            schema.replace(protocols / schema.name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--plugin-dir", type=Path, default=DEFAULT_PLUGIN,
                        help="target LuauFlowCore plugin directory (defaults to the UE example)")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--copy", action="store_true", help="replace synced directories with physical copies")
    modes.add_argument("--bundle", action="store_true",
                       help="bundle the tools and Core schemas; require Win64 Luau and LuauFlowCompiler")
    parser.add_argument("--clean", action="store_true", help="explicitly request the cleanup already performed by --copy or --bundle")
    prebuilt = parser.add_mutually_exclusive_group()
    prebuilt.add_argument("--build-luau", action="store_true", help="build and install Win64 libraries with BuildLuau.py")
    prebuilt.add_argument("--sync-luau-prebuilt", action="store_true", help="copy LuauFlow/thirdparty/prebuilt/Win64 into the plugin")
    args = parser.parse_args()
    if args.clean and not (args.copy or args.bundle):
        parser.error("--clean requires --copy or --bundle")
    junction = not (args.copy or args.bundle)
    if junction and os.name != "nt":
        parser.error("junction mode requires Windows; use --copy --clean")

    try:
        plugin = args.plugin_dir.resolve()
        if plugin.is_relative_to(ROOT):
            raise ValueError(f"Choose a plugin directory outside the core source tree: {plugin}")
        directories = [(ROOT / source, managed_path(plugin, target)) for source, target in SYNC_DIRECTORIES]
        for source, _ in directories:
            if not source.is_dir():
                raise NotADirectoryError(source)
        bundle_compiler = None
        if args.bundle:
            bundle_compiler = next((path for path in compiler_candidates(ROOT) if path.is_file()), None)
            if bundle_compiler is None:
                raise ValueError("--bundle requires LuauFlowCompiler. Build the LuauFlowCompiler CMake target first.")
        if args.bundle or args.build_luau or args.sync_luau_prebuilt:
            prepare_prebuilt(plugin, args)
        for source, destination in directories:
            sync_directory(source, destination, junction)
        sync_bundle_files(plugin, bundle_compiler)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"SyncToUE: {error}", file=sys.stderr)
        return 1
    mode = "bundle" if args.bundle else "junction" if junction else "copy"
    print(f"Synced LuauFlowCore ({mode}): {plugin}")
    return 0


if __name__ == "__main__":
    sys.exit(main())

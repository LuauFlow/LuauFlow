# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Type-check and stage the enabled Luau script roots as UFS bytecode."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from uuid import uuid4


TOOL_ROOT = Path(__file__).resolve().parents[1]
PLUGIN_ALIASES = {
    "LuauFlowActor": "luauflow-actor",
    "LuauFlowMass": "luauflow-mass",
    "LuauFlowActorGAS": "luauflow-actor-gas",
}
STAGING_RULE = '+DirectoriesToAlwaysStageAsUFS=(Path="LuauFlowBytecode")'
COMPILER_NAME = "LuauFlowCompiler.exe" if os.name == "nt" else "LuauFlowCompiler"
ALIAS_NAME = re.compile(r"[a-zA-Z0-9_-]+")
MODULE_PART = re.compile(r"[a-zA-Z0-9_.-]+")


def compiler_candidates(root):
    return (root / "Tools" / COMPILER_NAME,
            root / "build/Release" / COMPILER_NAME, root / "build" / COMPILER_NAME)


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def enabled_plugins(project):
    descriptors = {path.stem: (path.parent, read_json(path))
                   for path in project.parent.joinpath("Plugins").rglob("*.uplugin")}
    explicit = {ref["Name"]: ref.get("Enabled", False) for ref in read_json(project).get("Plugins", [])}
    enabled = {name for name, (_, desc) in descriptors.items()
               if explicit.get(name, desc.get("EnabledByDefault", False))}
    pending = list(enabled)
    while pending:
        for ref in descriptors[pending.pop()][1].get("Plugins", []):
            name = ref["Name"]
            if (ref.get("Enabled", False) and name in descriptors and name not in enabled
                    and explicit.get(name, True)):
                enabled.add(name)
                pending.append(name)
    return {name: descriptors[name][0] for name in enabled}


def collect_scripts(project, core):
    directory = project.parent
    plugins = enabled_plugins(project)
    roots = {"game": directory / "Scripts", "luauflow": core / "LuauFlow", "luauflow-gen": core / "Generated"}
    roots.update({alias: plugins[name] / "Scripts" for name, alias in PLUGIN_ALIASES.items() if name in plugins})
    config = directory / ".luaurc"
    config = read_json(config) if config.is_file() else {}
    configured = config.get("aliases", {})
    if not isinstance(configured, dict):
        raise ValueError(".luaurc aliases must be an object")
    for alias, value in configured.items():
        if not ALIAS_NAME.fullmatch(alias) or not isinstance(value, str) or not value or "\0" in value:
            continue
        root = (directory / value).resolve()
        if root.is_dir():
            roots[alias] = root

    scripts = []
    resolved_roots = {}
    folded_aliases = set()
    for alias, root in sorted(roots.items()):
        root = root.resolve()
        if not root.is_dir():
            if alias in ("luauflow", "luauflow-gen"):
                raise ValueError(f"Script root @{alias} is missing: {root}")
            continue
        # luau-lsp folds alias names and Windows folds the staging directory names.
        if alias.lower() in folded_aliases:
            raise ValueError(f"Ambiguous script alias casing for @{alias}")
        folded_aliases.add(alias.lower())
        resolved_roots[alias] = root.as_posix()
        for path in sorted(root.rglob("*.luau")):
            if not path.is_file() or path.suffix != ".luau" or path.name.endswith(".d.luau"):
                continue
            relative = path.relative_to(root)
            # Match Runtime::NormalizeModule after stripping the source extension.
            if any(not MODULE_PART.fullmatch(part) or part.endswith(".")
                   for part in (*relative.parts[:-1], path.name.removesuffix(".luau"))):
                raise ValueError(f"Script path is inaccessible through the Runtime VFS: {path}")
            scripts.append((path, f"{alias}/{relative.as_posix()}"))
    config.setdefault("languageMode", "strict")
    config["aliases"] = resolved_roots
    return config, scripts


def analyze(lsp, project, scratch, config, scripts):
    luaurc = scratch / "Base.luaurc"
    luaurc.write_text(json.dumps(config), encoding="utf-8")
    command = [lsp, "analyze", "--platform=standard", "--base-luaurc", str(luaurc)]
    declarations = project / "Saved/LuauFlow/luauflow.d.luau"
    if declarations.is_file():
        command.extend(["--definitions", str(declarations)])

    def analyze_group(group):
        # An unattended Unreal Editor may start Python without a console stdin.
        result = subprocess.run(command + group, cwd=project, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                encoding="utf-8", errors="replace")
        print(result.stdout, end="")
        result.check_returncode()

    # Keep each invocation below the Windows process command-line limit.
    group, length = [], 0
    for path in dict.fromkeys(str(path) for path, _ in scripts):
        if group and length + len(path) > 16000:
            analyze_group(group)
            group, length = [], 0
        group.append(path)
        length += len(path) + 3
    if group:
        analyze_group(group)


def resolve_numeric_formulas(requested, scripts):
    available = {"@" + relative for _, relative in scripts}
    formulas = set()
    for path in requested:
        source_path = path if path.endswith(".luau") else path + ".luau"
        if source_path not in available:
            raise ValueError(f"Numeric formula is outside the enabled script roots or missing: {path}")
        formulas.add(source_path)
    return formulas


def stage(project, compiler, lsp, deterministic, optimization, debug, numeric_formulas=()):
    directory = project.parent
    ini = directory / "Config/DefaultGame.ini"
    if not ini.is_file() or STAGING_RULE not in ini.read_text(encoding="utf-8-sig").splitlines():
        raise ValueError(f"{ini} must contain {STAGING_RULE}")
    plugin = directory / "Plugins/LuauFlowCore"
    core = (plugin if (plugin / "Tools/CompileScripts.py").is_file() else TOOL_ROOT) / "Scripts"
    config, scripts = collect_scripts(project, core)
    if not scripts:
        raise ValueError("No Luau scripts found in the enabled roots")
    formulas = resolve_numeric_formulas(numeric_formulas, scripts)

    output = directory / "Content/LuauFlowBytecode"
    if output.resolve() != output:
        raise ValueError(f"Bytecode staging path must be inside the project and use physical directories: {output}")
    output.parent.mkdir(parents=True, exist_ok=True)
    scratch = output.parent / f".luauflow-compile-{uuid4().hex}"
    # Inherit Content's ACL so the published bytecode stays accessible after the rename.
    scratch.mkdir()
    try:
        analyze(lsp, directory, scratch, config, scripts)
        bytecode = scratch / "bytecode"
        manifest = []
        numeric_manifest = []
        for source, relative in scripts:
            target = (bytecode / relative).with_suffix(".luauc")
            target.parent.mkdir(parents=True, exist_ok=True)
            numeric = "@" + relative in formulas
            command = [compiler, "--input", str(source), "--output", str(target),
                       "--opt", str(0 if deterministic or numeric else optimization), "--debug", str(debug)]
            if numeric:
                command.append("--numeric-formula")
            elif deterministic:
                command += ["--deterministic", "--virtual-path", "@" + relative]
            result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True,
                                    encoding="utf-8", errors="replace")
            if result.stderr:
                print(result.stderr, file=sys.stderr, end="")
            if result.returncode:
                raise ValueError(f"Compilation failed for @{relative}")
            if deterministic or numeric:
                digest = result.stdout.strip()
                if digest != hashlib.sha256(target.read_bytes()).hexdigest():
                    raise ValueError(f"Compiler reported an incorrect SHA-256 for @{relative}")
                (numeric_manifest if numeric else manifest).append(f"@{relative}c\t{digest}\n")
        if deterministic:
            name = "deterministic_verified.manifest" if formulas else "det_verified.manifest"
            (bytecode / name).write_text("".join(manifest), encoding="utf-8", newline="\n")
        if numeric_manifest:
            (bytecode / "numeric_verified.manifest").write_text(
                "".join(numeric_manifest), encoding="utf-8", newline="\n")

        previous = scratch / "previous"
        if output.exists():
            output.rename(previous)
        try:
            bytecode.rename(output)
        except OSError:
            if previous.exists():
                previous.rename(output)
            raise
    finally:
        shutil.rmtree(scratch)
    print(f"Staged {len(scripts)} Luau bytecode modules in {output}")


def main():
    default_project = TOOL_ROOT.parents[1] if (TOOL_ROOT / "LuauFlowCore.uplugin").exists() else (
        TOOL_ROOT.parent / "LuauFlowWorkspace/LuauFlowUE")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", type=Path, default=default_project, help="UE project directory or .uproject file")
    parser.add_argument("--compiler", type=Path, help="path to the pinned LuauFlowCompiler executable")
    parser.add_argument("--lsp", default="luau-lsp", help="luau-lsp executable")
    parser.add_argument("--opt", type=int, choices=range(3), default=2)
    parser.add_argument("--debug", type=int, choices=range(3), default=1)
    parser.add_argument("--deterministic", action="store_true")
    parser.add_argument("--numeric-formula", action="append", default=[], metavar="@ALIAS/PATH",
                        help="validate and stage a numeric formula module (repeatable)")
    args = parser.parse_args()
    try:
        projects = list(args.project.glob("*.uproject")) if args.project.is_dir() else [args.project]
        if len(projects) != 1 or not projects[0].is_file():
            raise ValueError(f"Expected one .uproject at {args.project}")
        compiler = args.compiler or next((path for path in compiler_candidates(TOOL_ROOT) if path.is_file()), None)
        if not compiler or not compiler.is_file():
            raise ValueError("Build the LuauFlowCompiler CMake target or supply --compiler")
        lsp = shutil.which(args.lsp)
        if not lsp:
            raise ValueError(f"luau-lsp executable unavailable: {args.lsp}")
        stage(projects[0].resolve(), str(compiler.resolve()), lsp, args.deterministic, args.opt, args.debug,
              args.numeric_formula)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"CompileScripts: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Publish engine adapters and their dependencies. Development sync updates changed files only."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import tempfile
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
WORKSPACE = ROOT.parent / "LuauFlowWorkspace"
MANIFEST = ".luauflow-managed.json"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def checked(root, relative):
    path = root / relative
    if (Path(relative).is_absolute() or ".." in Path(relative).parts or
            path.resolve() != path or not path.is_relative_to(root) or path == root):
        raise ValueError(f"Unsafe destination: {relative}")
    return path


def sdk_baseline(root, files):
    """Explicit SDK maintenance only. Trust the exact bytes committed to this checkout."""
    def git(*args):
        return subprocess.check_output(["git", "-C", root, *args])

    if Path(os.fsdecode(git("rev-parse", "--show-toplevel")).strip()).resolve() != root.resolve():
        raise ValueError("SDK refresh requires the LuauFlowUnity Git root")
    tracked = set(git("ls-tree", "-r", "--name-only", "HEAD", "--", "Packages").decode("utf8").splitlines())
    return {name: digest(git("show", "HEAD:" + name)) for name in files if name in tracked}


def publish(root, payload, clean, baseline=None):
    root = root.resolve()
    root.mkdir(parents=True, exist_ok=True)
    manifest = checked(root, MANIFEST)
    original = manifest.read_bytes() if manifest.is_file() else None
    previous = json.loads(original) if original is not None else {}
    if baseline:
        for name, known in baseline.items():
            path = checked(root, name)
            if path.is_file() and digest(path.read_bytes()) == known:
                previous[name] = known
    tracked = {} if clean else dict(previous)
    changes = {}
    for relative, data in payload.items():
        path = checked(root, relative)
        tracked[relative] = digest(data)
        if path.is_file():
            current = digest(path.read_bytes())
            if relative not in previous and current == tracked[relative]:
                del tracked[relative]  # identical bytes do not transfer ownership
                continue
            if current != previous.get(relative):
                raise ValueError(f"Refusing to overwrite unowned or locally edited file: {path}")
            if current == tracked[relative]:
                continue
        changes[relative] = data
    if clean:
        for name in previous.keys() - payload.keys():
            path = checked(root, name)
            if path.is_file():
                if digest(path.read_bytes()) != previous[name]:
                    raise ValueError(f"Preserving locally modified file: {path}")
                changes[name] = None
    index = (json.dumps(tracked, sort_keys=True, indent=2) + "\n").encode()
    if not changes and original == index:
        return 0
    changes[MANIFEST] = index
    # Move each old file aside and verify it again. Hard-link publication never
    # replaces a file created between preflight and installation.
    stage = Path(tempfile.mkdtemp(dir=root, prefix=".luauflow-sync-"))
    history = []
    keep = False
    try:
        for i, data in enumerate(changes.values()):
            if data is not None:
                (stage / str(i)).write_bytes(data)
        for i, (relative, data) in enumerate(changes.items()):
            dest = checked(root, relative)
            dest.parent.mkdir(parents=True, exist_ok=True)
            backup = stage / "backup" / relative
            expected = previous.get(relative) if relative != MANIFEST else (
                digest(original) if original is not None else None)
            if dest.exists():
                if not dest.is_file() or expected is None:
                    raise ValueError(f"Unexpected file: {dest}")
                backup.parent.mkdir(parents=True, exist_ok=True)
                os.replace(dest, backup)
            history.append((dest, backup, None))
            if backup.exists() and digest(backup.read_bytes()) != expected:
                raise ValueError(f"File changed during synchronization: {dest}")
            if data is not None:
                os.link(stage / str(i), dest)
                history[-1] = (dest, backup, digest(data))
    except BaseException as error:
        failures = []
        for path, backup, installed in reversed(history):
            try:
                if installed and path.exists():
                    if digest(path.read_bytes()) != installed:
                        raise OSError(f"Modified after installation: {path}")
                    path.unlink()
                if backup.exists():
                    os.link(backup, path)
            except OSError as failure:
                failures.append(str(failure))
        if failures:
            keep = True
            raise RuntimeError(f"Rollback incomplete. Recover originals from {stage / 'backup'}: {failures}") from error
        raise
    finally:
        if not keep:
            shutil.rmtree(stage)
    return len(changes)-1


def native_meta(relative, windows):
    guid = hashlib.md5(relative.encode(), usedforsecurity=False).hexdigest()
    platform, editor = ("Win64", "Windows") if windows else ("Linux64", "Linux")
    return f"""fileFormatVersion: 2
guid: {guid}
PluginImporter:
  externalObjects: {{}}
  serializedVersion: 2
  isPreloaded: 0
  isOverridable: 0
  isExplicitlyReferenced: 0
  validateReferences: 1
  platformData:
  - first:
      Any:
    second:
      enabled: 0
      settings: {{}}
  - first:
      Editor: Editor
    second:
      enabled: 1
      settings:
        CPU: x86_64
        OS: {editor}
  - first:
      Standalone: {platform}
    second:
      enabled: 1
      settings:
        CPU: x86_64
""".encode()


def collect(engine, options):
    files = {}
    unity = engine == "Unity"
    source = WORKSPACE / ("LuauFlow" + engine)
    scripts = "Packages/com.luauflow.core/Scripts~" if unity else "addons/luauflow/Scripts"
    if unity and not (source / "Packages/com.luauflow.core/Editor").is_dir():
        raise FileNotFoundError(f"Clone LuauFlow/LuauFlowUnity into {source} before syncing")
    for folder in ("LuauFlow", "Generated"):
        directory = ROOT / "Scripts" / folder
        for f in directory.rglob("*.luau"):
            files[f"{scripts}/{folder}/{f.relative_to(directory).as_posix()}"] = f.read_bytes()
    for osname, filename in (("win-x64", "luauflow.dll"), ("linux-x64", "libluauflow.so")):
        path = options.build / filename
        if not path.is_file():
            path = options.build / "Release" / filename
        if not path.is_file() and not options.bundle and (os.name == "nt") != (osname == "win-x64"):
            continue
        prefix = "Packages/com.luauflow.core/Runtime/Plugins" if unity else "addons/luauflow/bin"
        name = f"{prefix}/{osname}/{filename}"
        files[name] = path.read_bytes()
        if unity:
            files[name + ".meta"] = native_meta(name, osname == "win-x64")
            folder_meta = f"{prefix}/{osname}.meta"
            files[folder_meta] = (source / folder_meta).read_bytes()
    libs = {"core": ["Protocol", "Runtime"], "object": ["Object"]}
    if unity and not options.without_entities:
        libs["entities"] = ["ECS"]
    for pkg, assemblies in libs.items():
        base = f"Packages/com.luauflow.{pkg}"
        if unity:
            tree = source / base
            for f in tree.rglob("*"):
                rel = f.relative_to(tree)
                if not f.is_file() or "Managed" in rel.parts or "Plugins" in rel.parts:
                    continue
                asset = rel.as_posix().removesuffix(".meta")
                if asset not in {"package.json", "Runtime", "Editor", "README.md", "LICENSE.md",
                                 "NOTICE.md", "Third Party Notices.md", "Linker~/link.xml"} and not (
                    rel.parts[0] in {"Runtime", "Editor"} and
                    (asset in {"Runtime/Managed", "Runtime/Plugins"} or asset.endswith((".cs", ".asmdef")))
                ):
                    continue
                data = f.read_bytes()
                if options.source and f.suffix == ".asmdef" and rel.parts[0] == "Runtime":
                    asm = json.loads(data)
                    asm["references"] += list(dict.fromkeys("LuauFlow." + x for x in ["Protocol","Runtime"] + assemblies))
                    data = json.dumps(asm, indent=2).encode()
                files[f"{base}/{rel.as_posix()}"] = data
        for lib in assemblies:
            name = "LuauFlow." + lib
            project = ROOT / "csharp" / name
            if unity and options.source:
                to = f"{base}/Runtime/Managed/{name}"
                deps = [] if lib == "Protocol" else ["LuauFlow.Protocol"]
                if lib not in ("Protocol", "Runtime"):
                    deps.append("LuauFlow.Runtime")
                files[f"{to}/{name}.asmdef"] = json.dumps(dict(name=name, references=deps,
                    allowUnsafeCode=lib == "Runtime", noEngineReferences=True), indent=2).encode()
                for f in project.rglob("*.cs"):
                    rel = f.relative_to(project)
                    if not set(rel.parts) & {"bin","obj"}:
                        files[f"{to}/{rel.as_posix()}"] = f.read_bytes()
            elif unity or options.bundle or options.target and options.target.resolve() != source.resolve():
                to = f"{base}/Runtime/Managed" if unity else "addons/luauflow/managed"
                files[f"{to}/{name}.dll"] = (project / "bin/Release/netstandard2.1" / (name+".dll")).read_bytes()
                if unity:
                    meta = f"{to}/{name}.dll.meta"
                    files[meta] = (source / meta).read_bytes()
    if unity:
        if options.validation:
            files.update(validation_files(options.build, options.without_entities))
    else:
        for f in (source/"addons/luauflow").glob("*.cs"):
            files[f.relative_to(source).as_posix()] = f.read_bytes()
        for name in ("project.godot", "LuauFlow.Godot.csproj"):
            # An existing game owns its project settings and assembly definition.
            if options.target and (options.target/name).is_file():
                manifest = options.target/MANIFEST
                owned = json.loads(manifest.read_text("utf8")) if manifest.is_file() else {}
                if name not in owned:
                    continue
            if options.target and name.endswith(".csproj") and not (options.target/name).exists() and any(options.target.glob("*.csproj")):
                continue
            files[name] = (source/name).read_bytes()
    if options.bundle:
        files["Tools/LuauFlowBufferGen.py"] = (ROOT/"Tools/LuauFlowBufferGen.py").read_bytes()
        for f in (ROOT/"Protocols").glob("Core*.buffer.yaml"):
            files["Protocols/"+f.name] = f.read_bytes()
    return files


def validation_files(build, without_entities, read_fixture=None):
    """Copy only test inputs to an explicit verification project. Never publish oracle output."""
    packages = WORKSPACE / "LuauFlowUnity/Packages"
    def read(package, name):
        path = f"com.luauflow.{package}/Tests~/{name}"
        return read_fixture("Packages/" + path) if read_fixture else (packages / path).read_bytes()
    scripts = "Assets/StreamingAssets/LuauFlow/Scripts/Game"
    files = {
        "Assets/Editor/LuauFlowBuild.cs": read("object", "LuauFlowBuild.cs"),
        "Assets/LuauFlow/Validation/Lockstep.cs": (ROOT/"csharp/LuauFlow.Validation/Lockstep.cs").read_bytes(),
        "Assets/StreamingAssets/LuauFlow/host-oracle.bin": (build/"host-oracle.bin").read_bytes(),
        f"{scripts}/lockstep.luau": (ROOT/"tests/fixtures/host/lockstep.luau").read_bytes(),
    }
    for name in ("ValidationController.cs", "PatrolExecutor.cs"):
        files["Assets/LuauFlow/Validation/" + name] = read("object", name)
    # A pinned pre-isolation package has only the default policy and can consume
    # the first 10k block of the same oracle, without referencing Phase 7 types.
    if read_fixture and b"LF_ISOLATION_PASS" not in files["Assets/LuauFlow/Validation/ValidationController.cs"]:
        key = "Assets/LuauFlow/Validation/Lockstep.cs"
        files[key] = b"#define LF_LEGACY_SDK\n" + files[key]
    for name in ("patrol.luau", "query_smoke.luau"):
        files[f"{scripts}/{name}"] = read("object", name)
    if not without_entities:
        files["Assets/LuauFlow/Validation/MixedValidation.cs"] = read("entities", "MixedValidation.cs")
        files[f"{scripts}/load.luau"] = read("entities", "load.luau")
    return files


def main(engine):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", type=Path)
    parser.add_argument("--build", type=Path, default=ROOT/"build")
    parser.add_argument("--copy", action="store_true", help="Explicit copy mode for CI")
    parser.add_argument("--clean", action="store_true", help="Remove stale, previously published files only")
    parser.add_argument("--bundle", action="store_true")
    parser.add_argument("--refresh-sdk", action="store_true",
                        help="Allow updating unmodified Git-tracked dependencies in the Unity SDK checkout")
    parser.add_argument("--source", action="store_true")
    parser.add_argument("--validation", action="store_true")
    parser.add_argument("--without-entities", action="store_true")
    args = parser.parse_args()
    canonical = WORKSPACE / ("LuauFlow" + engine)
    target = args.target or (args.build / "bundle" / engine if args.bundle else canonical)
    if engine == "Godot" and (args.source or args.without_entities or args.validation):
        parser.error("source, validation and without-entities are Unity options")
    if args.refresh_sdk and (engine != "Unity" or target.resolve() != canonical.resolve() or args.bundle):
        parser.error("--refresh-sdk is only for the Unity SDK checkout")
    if args.validation and (target.resolve() == canonical.resolve() or args.bundle):
        parser.error("Validation fixtures require an isolated --target and cannot be bundled")
    if target.resolve() == canonical.resolve() and (args.without_entities or args.source):
        parser.error("Use --target for an isolated source or Object-only project")
    content = collect(engine, args)
    if engine == "Unity" and target.resolve() == canonical.resolve():
        # Never remove the workspace's legacy Assets or replace hand-authored adapters.
        content = {name: data for name, data in content.items()
                   if "/Scripts~/" in name or name.endswith((".dll", ".so", ".dll.meta", ".so.meta"))}
        baseline = sdk_baseline(target, content) if args.refresh_sdk else None
        count = publish(target, content, False, baseline)
    else:
        if target.resolve() == canonical.resolve():
            # The Godot workspace owns its project files and adapters.
            content = {name: data for name, data in content.items()
                       if not name.endswith((".cs", ".csproj", ".godot"))}
        # Reconcile mutually exclusive modes and optional packages in isolated targets.
        count = publish(target, content, args.clean or args.bundle or engine == "Unity")
    print(f"{engine}: {len(content)} files, {count} updated in {target}")

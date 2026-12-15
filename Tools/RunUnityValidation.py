# Copyright 2026 TXH Cat. Licensed under the Apache License, Version 2.0.
"""Build isolated Win64 Release Players with a pinned Unity Editor and verify their actual logs."""
import argparse
import json
import re
from pathlib import Path
import subprocess
import sys
import uuid
import tempfile

from sync_hosts import publish, validation_files

ROOT = Path(__file__).resolve().parents[1]
REPO = "https://github.com/LuauFlow/LuauFlowUnity.git"


def execute(command, log, timeout):
    flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    status = subprocess.run([str(x) for x in command] + ["-logFile",str(log)], timeout=timeout,
                            cwd=ROOT, creationflags=flags)
    text = log.read_text("utf8", errors="replace") if log.exists() else ""
    for line in text.splitlines():
        if line.startswith("LF_") or "error CS" in line:
            print(line, flush=True)
    if status.returncode:
        raise RuntimeError(f"Exit {status.returncode}, see {log}")
    return text


def git_packages(revision, mixed):
    if not re.fullmatch(r"[0-9a-f]{40}|v[0-9]+\.[0-9]+\.[0-9]+", revision):
        raise ValueError("Expected a full commit SHA or vX.Y.Z release tag")
    names = ["core", "object"] + (["entities"] if mixed else [])
    url = REPO + "?path=/Packages/"
    return {"com.luauflow." + n: url + "com.luauflow." + n + "#" + revision for n in names}


def git_fixtures(build, revision, mixed):
    # The validation source must come from the same revision as the installed UPM packages.
    with tempfile.TemporaryDirectory(dir=build, prefix=".luauflow-validation-") as tmp:
        def git(*args):
            return subprocess.check_output(["git", "-C", tmp, *args])
        git("init", "-q", "--bare")
        git("fetch", "-q", "--depth=1", REPO, revision)
        sha = git("rev-parse", "FETCH_HEAD^{commit}").decode("ascii").strip()
        return sha, validation_files(build, not mixed, lambda path: git("show", sha + ":" + path))


def verify_install(project, revision, packages):
    locked = json.loads((project/"Packages/packages-lock.json").read_text("utf8"))["dependencies"]
    hashes = set()
    for name, url in packages.items():
        entry = locked[name]
        if entry["source"] != "git" or entry["version"] != url or (project/"Packages"/name).exists():
            raise RuntimeError(f"Unexpected {name} source: {entry}")
        hashes.add(entry["hash"])
    if len(hashes) != 1 or (not revision.startswith("v") and revision not in hashes):
        raise RuntimeError(f"Unexpected package revisions: {hashes}")
    if "com.luauflow.entities" not in packages and "com.unity.entities" in locked:
        raise RuntimeError("Object-only project unexpectedly loaded Entities")
    if "com.luauflow.entities" in packages and locked["com.unity.entities"]["version"] != "1.3.14":
        raise RuntimeError("Unexpected Entities version")
    print("LF_GIT " + next(iter(hashes)), flush=True)


def verify_player_metrics(player, run, mixed, dual=False):
    if re.search(r"^(?:[\w.]*Exception:|Assertion failed|AssertException:|Unhandled Exception:)", player, re.MULTILINE):
        raise RuntimeError(f"Player exception ({run})")
    if mixed:
        for probe in ("LF_GC_PROBE", "LF_GC_POST"):
            result = re.search(r"^" + probe + r" tiny=(\d+) large=(\d+)$", player, re.MULTILINE)
            if not result or int(result[1]) < 1 or int(result[2]) < 512:
                raise RuntimeError(f"Missing or ineffective allocation probe ({run})")
        line = next((s for s in player.splitlines() if s.startswith("LF_MIXED ")), "")
        metrics = {k:float(v) for k,v in re.findall(r"(\w+)=([0-9.Ee+-]+)", line)}
        if not (metrics["seconds"] >= 60 and metrics["frames"] == metrics["steps"] - 120 and
                metrics["frames"] >= 3000 and metrics["minIntents"] >= 200 and
                metrics["ecs"] == (1000 if dual else 2000) and metrics["objects"] == 50 and (dual or metrics["maxMs"] <= .5) and
                metrics["gcBytes"] == 0 and metrics["multiStep"] > 0 and metrics["stale"] == 1 and
                metrics["receipts"] == (75 if dual else 150) * metrics["steps"] and metrics["objectReceipts"] == 50 * metrics["steps"]):
            raise RuntimeError(f"Invalid performance report ({run})")


def validate(editor, version, build, backend, mixed, source, revision=None):
    tag = version + ("-mixed" if mixed else "-object") + ("-source" if source else "")
    packages = git_packages(revision, mixed) if revision else {}
    tag += "-" + uuid.uuid4().hex[:10]
    project = build / "UnityValidation" / tag
    output = build / "Players" / tag / backend / "LuauFlow.exe"
    run = build / "ValidationReports" / (tag + "-" + backend)
    for directory in (project, output.parent, run):
        if directory.resolve() != directory:
            raise RuntimeError(f"Linked validation path: {directory}")
        directory.mkdir(parents=True, exist_ok=False)
    (project / ".luauflow-validation").write_text(tag, encoding="utf8")
    print(run, flush=True)
    (project / "ProjectSettings").mkdir(parents=True, exist_ok=True)
    (project / "Packages").mkdir(exist_ok=True)
    (project / "Assets").mkdir(exist_ok=True)
    (project/"ProjectSettings/ProjectVersion.txt").write_text("m_EditorVersion: " + version + "\n", encoding="utf8")
    # A transitive 1.3.14 request may resolve to a newer Unity-recommended version.
    # Pin the registry package as a direct project dependency for the compatibility gate.
    dependencies = dict(packages)
    if mixed:
        dependencies["com.unity.entities"] = "1.3.14"
    (project/"Packages/manifest.json").write_text(json.dumps({"dependencies":dependencies}),encoding="utf8")
    if revision:
        sha, inputs = git_fixtures(build, revision, mixed)
        publish(project, inputs, True)
    else:
        copy = [sys.executable, ROOT/"Tools/SyncToUnity.py", "--copy", "--validation", "--clean",
                "--target", project, "--build", build]
        if not mixed:
            copy.append("--without-entities")
        if source:
            copy.append("--source")
        subprocess.run([str(x) for x in copy],check=True)
    args = [editor, "-batchmode", "-nographics", "-quit", "-projectPath", project,
            "-executeMethod", "LuauFlowBuild.Build", "-lfVersion", version, "-lfOutput", output]
    if mixed:
        args.append("-lfMixed")
    if backend == "il2cpp":
        args.append("-lfIl2cpp")
    expected = "IL2CPP stripping=High" if backend == "il2cpp" else "Mono2x stripping=Disabled"
    info = execute(args, run/"Build.log", 1800)
    if "LF_VERSION "+version not in info.splitlines() or "LF_BUILD Succeeded backend="+expected not in info.splitlines():
        raise RuntimeError(f"Unexpected Unity build configuration ({run})")
    if revision:
        verify_install(project, sha, packages)
    for unexpected in ("LuauFlow/link.xml", "StreamingAssets/LuauFlow/Scripts/LuauFlow",
                       "StreamingAssets/LuauFlow/Scripts/Generated", "StreamingAssets/LuauFlow/PackageScripts"):
        if (project / "Assets" / unexpected).exists():
            raise RuntimeError(f"SDK leaked into project Assets: {unexpected}")
    player = execute([output,"-batchmode","-nographics"], run/"Player.log", 180)
    if not re.search(r"^Initialize engine version: " + re.escape(version) + r" ", player, re.MULTILINE):
        raise RuntimeError(f"Unexpected Player engine version ({run})")
    verify_player_metrics(player, run, mixed)
    lines = set(player.splitlines())
    checks = {"LF_PLAYER_PASS mixed"} if mixed else {
        "LF_LOCKSTEP 10000 frames matched, catalog 8A52A4B0A2A3AB8D, completed 1131",
        "LF_QUERY_PASS", "LF_LIFECYCLE_PASS", "LF_ISOLATION_PASS", "LF_PLAYER_PASS patrol=1 chase=1 receipts=2 cancel=1 unbound=1"}
    if revision:
        checks.discard("LF_ISOLATION_PASS")
    if mixed and not revision and "LF_ECS_DISPOSAL_PASS" not in lines:
        raise RuntimeError("Missing nested ECS disposal check")
    if mixed and not revision and "LF_PLAYER_PASS mixed" in lines:
        for mode in ("off", "static", "dynamic"):
            dual = execute([output, "-batchmode", "-nographics", "-lfDual", mode], run/f"Dual-{mode}.log", 180)
            verify_player_metrics(dual, run, True, dual=True)
            if ("LF_PLAYER_FAIL" in dual or "LF_PLAYER_PASS mixed" not in dual.splitlines() or f"LF_TOTAL mode={mode} " not in dual or
                    sorted(re.findall(r"^LF_TIMING key=([01]) vmBytes=[1-9]\d* gcBytes=0 ", dual, re.MULTILINE)) != ["0", "1"]):
                raise RuntimeError(f"Dual runtime gate failed ({mode}, {run})")
    if "LF_PLAYER_FAIL" in player or not checks.issubset(lines):
        raise RuntimeError(f"Incomplete Player verification ({run})")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--editor", required=True, type=Path)
    p.add_argument("--version", required=True, choices=["6000.3.18f1", "2022.3.14f1"])
    p.add_argument("--backend", choices=["both","mono","il2cpp"], help="Default: both for Object, IL2CPP for mixed")
    p.add_argument("--build", type=Path, default=ROOT/"build")
    p.add_argument("--mixed", action="store_true")
    p.add_argument("--source", action="store_true")
    p.add_argument("--git-ref", help="Install packages from GitHub by SHA or vX.Y.Z in a separate project")
    a = p.parse_args()
    if a.git_ref and a.source:
        p.error("--source and --git-ref are mutually exclusive")
    if a.mixed and a.version == "2022.3.14f1":
        p.error("Entities 1.3.14 requires Unity 2022.3.20f1 or newer")
    if a.mixed and a.backend not in (None, "il2cpp"):
        p.error("Mixed allocation verification requires the Win64 IL2CPP collector counter")
    selected = a.backend or ("il2cpp" if a.mixed else "both")
    for backend in (["mono","il2cpp"] if selected == "both" else [selected]):
        validate(a.editor.resolve(), a.version, a.build.resolve(), backend, a.mixed, a.source, a.git_ref)


if __name__ == "__main__":
    main()

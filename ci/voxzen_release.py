#!/usr/bin/env python3
"""Voxzen Skiko release entry point. No mutation in plan/versions/status/verify/guard."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from voxzen_build import ROOT, build, candidate, preflight, read_candidate, run
from voxzen_packages import (APPLE, REPO, REQUIRED, VERSION, WINDOWS, Registry,
                             credentials, require)

WORKFLOW = "publish-voxzen.yml"
PROPERTIES = ROOT / "skiko/gradle.properties"
SCOPES = ("all", "windows-dry-run", "windows", "portable", "macos-recovery")


def git(*args, cwd=ROOT):
    return subprocess.check_output(["git", *args], encoding="utf-8", cwd=cwd).strip()


def origin(repo, name):
    urls = {f"{p}{name}{s}" for p in ("https://github.com/", "git@github.com:", "ssh://git@github.com/")
            for s in ("", ".git")}
    require(git("remote", "get-url", "origin", cwd=repo) in urls and
            git("remote", "get-url", "--push", "--all", "origin", cwd=repo) in urls,
            f"Expected single origin for {name}")


def declared():
    versions = re.findall(r"^deploy\.version=(\S+)$", PROPERTIES.read_text(encoding="utf-8"), re.M)
    require(len(versions) == 1 and VERSION.fullmatch(versions[0]), "Check deploy.version")
    return versions[0]


def source(version, publish):
    origin(ROOT, REPO)
    require(git("branch", "--show-current") == "voxzen", "Select the voxzen branch")
    commit = git("rev-parse", "HEAD")
    require(not git("status", "--porcelain", "--untracked-files=normal"),
            "Inspect and commit the exact release tree first")
    require(declared() == version, "Requested version differs from deploy.version")
    if publish:
        remote = git("ls-remote", "--exit-code", "origin", "refs/heads/voxzen").split()[0]
        require(remote == commit, "Local HEAD differs from the published voxzen branch")
    return commit


def scope_modules(scope):
    return {"all": REQUIRED, "windows": WINDOWS, "portable": REQUIRED - WINDOWS,
            "macos-recovery": REQUIRED, "windows-dry-run": set()}[scope]


def verify_scope(registry, version, scope, expected=None):
    modules = scope_modules(scope)
    if expected is not None:
        require(scope == "all" and set(expected) == REQUIRED, "Check the entire Mac candidate")
    done, hashes = registry.check(version, modules, expected)
    require(modules == done, f"Missing publications: {sorted(modules-done)}")
    print(version, scope, "verified:", sorted(hashes))


def gate(registry, version, scope):
    if scope == "windows-dry-run":
        return
    if scope != "macos-recovery":
        registry.check(version, scope_modules(scope), presence_only=True)
        return
    done, _ = registry.check(version)
    expected = REQUIRED - APPLE
    require(done == expected, f"Unsafe {scope} recovery. Published modules: {sorted(done)}")


def check_dispatch(version, sha, scope):
    require(os.getenv("GITHUB_REPOSITORY") == REPO and os.getenv("GITHUB_EVENT_NAME") == "workflow_dispatch"
            and os.getenv("GITHUB_REF") == "refs/heads/voxzen", "Expected dispatch on zeshipalace/skiko@voxzen")
    require(version == declared(), "Version mismatch at checkout")
    require(sha == git("rev-parse", "HEAD") == os.getenv("GITHUB_SHA"), "Dispatch SHA mismatch")
    if scope == "macos-recovery":
        require_recovery_source(matching_runs(sha), version)
    if scope != "windows-dry-run":
        gate(Registry(credentials()), version, scope)


def matching_runs(commit):
    return json.loads(subprocess.check_output([
        "gh", "run", "list", "--repo", REPO, "--workflow", WORKFLOW, "--branch", "voxzen",
        "--commit", commit, "--event", "workflow_dispatch", "--limit", "100",
        "--json", "databaseId,displayTitle,status,conclusion,url"
    ], text=True))


def require_recovery_source(runs, version):
    # Never complete a previous release using newer code with the same deploy.version.
    jobs = {"Publish (Linux x64 + shared artifacts)", "Publish Linux arm64 runtime", "Publish Windows runtimes"}
    for run_info in runs:
        if run_info["displayTitle"] != f"Voxzen {version} / all" or run_info["status"] != "completed":
            continue
        result = json.loads(subprocess.check_output([
            "gh", "run", "view", str(run_info["databaseId"]), "--repo", REPO, "--json", "jobs"
        ], text=True))
        if jobs <= {job["name"] for job in result["jobs"] if job["conclusion"] == "success"}:
            return
    raise ValueError("No matching full CI release with successful non-Apple jobs on this commit")


def dispatch(version, scope, resume):
    commit = source(version, True)
    runs = matching_runs(commit)
    title = f"Voxzen {version} / {scope}"
    same = [r for r in runs if r["displayTitle"] == title]
    if same:
        print("Existing run:", same[0]["url"])
        require(resume, "Inspect the existing run. Use --resume to check its result without redispatch")
        if same[0]["status"] == "completed":
            require(same[0]["conclusion"] == "success", "Run did not succeed. Inspect jobs before recovery")
        else:
            subprocess.run(["gh", "run", "watch", str(same[0]["databaseId"]), "--repo", REPO, "--exit-status"],
                           check=True)
        if scope != "windows-dry-run":
            verify_scope(Registry(credentials()), version, scope)
        return
    require(not resume, "No matching run. Check Actions before dispatching")
    require(all(r["status"] == "completed" for r in runs), "Another run is active on this commit")
    if scope == "macos-recovery":
        require_recovery_source(runs, version)
    if scope != "windows-dry-run":
        gate(Registry(credentials()), version, scope)
    subprocess.run(["gh", "workflow", "run", WORKFLOW, "--repo", REPO, "--ref", "voxzen",
                    "-f", f"scope={scope}", "-f", f"expected_sha={commit}", "-f", f"version={version}"], check=True)
    print(f"Dispatched {title} at {commit}. Use the same command with --resume to wait and verify.")


def upload_plan(registry, version, modules, resume):
    if not resume:
        registry.check(version, modules, presence_only=True)
        return sorted(modules)
    done, _ = registry.check(version, modules, modules)
    return sorted(set(modules) - done)


def publish_local(version, resume):
    require(sys.platform == "darwin" and not os.getenv("GITHUB_ACTIONS"), "Local publication requires a Mac")
    commit = source(version, True)
    auth = credentials()
    registry = Registry(auth)
    if not resume:
        gate(registry, version, "all")
        build(version, commit)
    repo, modules = read_candidate(version, commit)
    missing = upload_plan(registry, version, modules, resume)
    if missing:
        require(source(version, True) == commit, "Branch moved while building")
        require(read_candidate(version, commit) == (repo, modules), "Candidate changed during remote checks")
        print("Publishing verified modules:", ", ".join(missing), flush=True)
        run(["./gradlew", "-p", "ci/voxzen-maven", "--no-daemon", "--no-configuration-cache",
             "-Dorg.gradle.internal.http.socketTimeout=1200000", f"-Pstage={repo}",
             f"-PreleaseVersion={version}", "-Pmodules=" + ",".join(missing), "publish"],
            extra={"VOXZEN_VERIFIED_UPLOAD": version, "VOXZEN_UPLOAD_USER": auth[0], "VOXZEN_UPLOAD_TOKEN": auth[1]})
    registry.verify(version, modules)
    print("Verified GitHub Packages against", candidate(version, commit) / "manifest.json")


def sync(repo, version, registry, expected=None):
    repo = repo.resolve()
    origin(repo, "zeshipalace/Voxzen")
    props = repo / "gradle.properties"
    before = props.read_bytes()
    key = rb"(?m)^voxzen\.skiko\.version=([^\s]+)(?=\r?$)"
    values = re.findall(key, before)
    require(len(values) == 1 and VERSION.fullmatch(values[0].decode()), "Ambiguous Voxzen Skiko dependency")
    current = values[0].decode()
    if current != version:
        for ref in ("HEAD:gradle.properties", ":gradle.properties"):
            prior = re.findall(key, git("show", ref, cwd=repo).encode())
            require(prior == values, "Existing Skiko version edit. Inspect before merging")
    print(f"Voxzen {git('branch', '--show-current', cwd=repo)}: {current} -> {version}")
    hashes = registry.verify(version, expected)
    with tempfile.TemporaryDirectory() as directory:
        manifest = Path(directory) / "hashes.json"
        manifest.write_text(json.dumps(hashes))
        # Resolve with a command-line override first, leaving the checkout untouched on failure.
        wrapper = repo / ("gradlew.bat" if os.name == "nt" else "gradlew")
        subprocess.run([wrapper, "--no-configuration-cache", "-I", ROOT / "ci/verify-voxzen.gradle",
                        "-Pbuildkonfig.flavor=debugSteam",
                        f"-Pvoxzen.skiko.version={version}", "-Pvoxzen.skiko.mavenLocal=false",
                        f"-PvoxzenCheckedHashes={manifest}", ":desktopApp:verifyVoxzenSkiko"], cwd=repo, check=True)
    require(props.read_bytes() == before, "Voxzen properties changed during verification")
    if current != version:
        props.write_bytes(re.sub(key, b"voxzen.skiko.version=" + version.encode(), before))
    print("Verified Voxzen runtime. No client changes staged, committed or pushed.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    modes.add_parser("plan")
    modes.add_parser("versions")
    modes.add_parser("doctor")
    for mode in ("status", "verify", "ci", "guard", "build", "local", "sync"):
        cmd = modes.add_parser(mode)
        cmd.add_argument("version")
        if mode in ("ci", "guard", "verify"):
            cmd.add_argument("--scope", choices=SCOPES, default="all")
        if mode in ("ci", "local"):
            cmd.add_argument("--resume", action="store_true")
        if mode in ("sync", "verify"):
            cmd.add_argument("--candidate", metavar="SHA", help="Compare every file with the original Mac build")
        if mode == "guard":
            cmd.add_argument("--sha", required=True)
        if mode == "sync":
            cmd.add_argument("--voxzen", required=True, type=Path)
    args = parser.parse_args()
    if args.mode == "plan":
        print("Version:", declared(), "HEAD:", git("rev-parse", "HEAD"))
        print(git("status", "--short", "--branch"))
        return
    if args.mode == "doctor":
        print("Mac toolchain ready:", preflight())
        return
    if args.mode == "versions":
        print("AWT index only. Check individual releases with status or verify.")
        print(*Registry(credentials()).versions(), sep="\n")
        return
    version = args.version
    require(VERSION.fullmatch(version), "Expected an exact version such as 0.156.1-voxzen.4")
    expected = None
    if getattr(args, "candidate", None) is not None:
        require(re.fullmatch("[0-9a-f]{40}", args.candidate), "Specify the full candidate commit")
        _, expected = read_candidate(version, args.candidate)
    if args.mode == "guard":
        check_dispatch(version, args.sha, args.scope)
    elif args.mode == "ci":
        dispatch(version, args.scope, args.resume)
    elif args.mode == "build":
        build(version, source(version, False))
    elif args.mode == "local":
        publish_local(version, args.resume)
    elif args.mode == "sync":
        sync(args.voxzen, version, Registry(credentials()), expected)
    elif args.mode == "status":
        done, _ = Registry(credentials()).check(version)
        print("Verified:", sorted(done), "Missing:", sorted(REQUIRED - done))
    else:
        require(args.scope != "windows-dry-run", "Dry runs do not publish packages")
        verify_scope(Registry(credentials()), version, args.scope, expected)


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        sys.exit(str(exc))

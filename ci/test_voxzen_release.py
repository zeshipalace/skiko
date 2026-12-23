"""Offline release checks. No access to a developer registry, real Git remotes or SDK."""
from hashlib import sha256
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch
from zipfile import ZipFile

import voxzen_build as builder
import voxzen_packages as pkg
import voxzen_release as cli

VERSION = "0.156.1-voxzen.4"
SHA = "a" * 40


class FakeRegistry(pkg.Registry):
    def __init__(self, files):
        self.files = files

    def fetch(self, relative, path):
        if relative == "skiko-awt/maven-metadata.xml":
            path.write_text("<metadata><artifactId>skiko-awt</artifactId></metadata>")
            return True
        if relative not in self.files:
            return False
        path.write_bytes(self.files[relative])
        return True


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def module(self, name="skiko-awt-runtime-windows-x64", *, cpu=0x8664):
        folder = self.root / pkg.PATH / name / VERSION
        folder.mkdir(parents=True)
        stem = f"{name}-{VERSION}"
        for kind in ("sources", "javadoc"):
            with ZipFile(folder / f"{stem}-{kind}.jar", "w"):
                pass
        (folder / (stem + ".pom")).write_text(
            f"<project><groupId>{pkg.GROUP}</groupId><artifactId>{name}</artifactId>"
            f"<version>{VERSION}</version></project>")
        with ZipFile(folder / (stem + ".jar"), "w") as archive:
            binary = (b"MZ".ljust(60, b"\0") + struct.pack("<I4sH", 64, b"PE\0\0", cpu) +
                      b"Java_org_jetbrains_skiko_renderer_Direct3DRenderer_createDirectXDevice")
            archive.writestr("skiko-windows-x64.dll", binary)
            archive.writestr("skiko-windows-x64.dll.sha256", sha256(binary).hexdigest())
        return name, {f"{name}/{VERSION}/{f.name}": f.read_bytes() for f in folder.iterdir()}

    def test_local_matrix_and_no_remote_publish_tasks(self):
        builds = dict(builder.commands("/xwin"))
        self.assertEqual(len(builds), 7)
        self.assertEqual(set(builds) - {"ios"}, {f"{o}-{a}" for o, a in pkg.DESKTOP.values()})
        self.assertEqual(sum(":publishToBuildRepo" in args for args in builds.values()), 1)
        for key, args in builds.items():
            self.assertEqual("-Pskiko.windows.crossRoot=/xwin" in args, key.startswith("windows-"))
            self.assertNotIn("VoxzenGitHubPackages", " ".join(args))
        self.assertIn(":publishSkikoJvmRuntimeWindowsArm64PublicationToBuildRepoRepository",
                      builds["windows-arm64"])

    def test_local_root_metadata_only_advertises_release_native_targets(self):
        builds = dict(builder.commands("/xwin"))
        root = builds["linux-x64"]
        ios = {"-Pskiko.native.ios.arm64.enabled=true",
               "-Pskiko.native.ios.simulatorArm64.enabled=true"}
        self.assertEqual({arg for arg in builds["ios"] if arg.startswith("-Pskiko.native.")}, ios)
        self.assertEqual({arg for arg in root if arg.startswith("-Pskiko.native.")},
                         ios | {"-Pskiko.native.linux.enabled=true"})
        self.assertIn(":publishToBuildRepo", root)
        excluded = {root[i + 1] for i, arg in enumerate(root) if arg == "-x"}
        self.assertEqual(excluded, {":publishIosArm64PublicationToBuildRepoRepository",
                                    ":publishIosSimulatorArm64PublicationToBuildRepoRepository"})
        self.assertEqual(excluded, {arg for arg in builds["ios"] if arg.startswith(":publish")})

    def test_docker_runs_both_architectures_without_credentials_or_android(self):
        for target, arch in (("linux-x64", "amd64"), ("linux-arm64", "arm64")):
            with patch.object(builder, "run") as runner:
                builder.linux_build(self.root, target, ["./gradlew"])
            build, execute = [call.args[0] for call in runner.call_args_list]
            self.assertIn("desktop", build)
            self.assertIn(f"linux/{arch}", execute)
            self.assertNotIn("TOKEN", " ".join(execute))
            self.assertNotIn("gh", execute)

    def test_mac_doctor_requires_arm64_libraries_and_linux_container_engine(self):
        env = dict(DEVELOPER_DIR=str(self.root), SKIKO_XWIN_ROOT=str(self.root), SKIKO_WINDOWS_JDK=str(self.root))
        for folder in ("Platforms", "sdk/include/winrt", "sdk/include/ucrt"):
            (self.root / folder).mkdir(parents=True)
        for header in ("include/jni.h", "include/win32/jni_md.h", "crt/include/vector",
                       "sdk/include/um/d3d12.h", "sdk/include/shared/dxgi.h"):
            file = self.root / header
            file.parent.mkdir(parents=True, exist_ok=True)
            file.touch()
        for arch in ("x86_64", "aarch64"):
            for lib in (f"crt/lib/{arch}/libcmt.lib", f"sdk/lib/um/{arch}/D3D12.lib", f"sdk/lib/ucrt/{arch}/libucrt.lib"):
                file = self.root / lib
                file.parent.mkdir(parents=True, exist_ok=True)
                file.touch()
        with (patch.dict(builder.os.environ, env), patch.object(builder.sys, "platform", "darwin"),
              patch.object(builder.platform, "machine", return_value="arm64"), patch.object(builder.shutil, "which"),
              patch.object(builder, "run"), patch.object(builder.subprocess, "check_output", return_value="linux") as info):
            self.assertEqual(builder.preflight(), self.root)
            info.return_value = "windows"
            with self.assertRaisesRegex(ValueError, "Linux containers"):
                builder.preflight()
            (self.root / "crt/lib/aarch64/libcmt.lib").unlink()
            with self.assertRaisesRegex(ValueError, "aarch64/libcmt.lib"):
                builder.preflight()

    def test_reject_wrong_architecture_and_incomplete_stage(self):
        name, _ = self.module(cpu=0xaa64)
        with self.assertRaisesRegex(ValueError, "architecture"):
            pkg.staged(self.root, VERSION, {name})
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            pkg.staged(self.root, VERSION)

    def test_indexed_version_blocks_new_publish_but_does_not_prove_completeness(self):
        remote = FakeRegistry({})
        with patch.object(remote, "versions", return_value=[VERSION]):
            with self.assertRaisesRegex(ValueError, "AWT index"):
                cli.gate(remote, VERSION, "all")
            with self.assertRaisesRegex(ValueError, "Missing publications"):
                remote.verify(VERSION)

    def test_resume_only_skips_byte_identical_modules(self):
        name, files = self.module()
        stage = pkg.staged(self.root, VERSION, {name})
        remote = FakeRegistry(files)
        self.assertEqual(cli.upload_plan(remote, VERSION, stage, True), [])
        self.assertEqual(cli.upload_plan(FakeRegistry({}), VERSION, stage, True), [name])
        with self.assertRaisesRegex(ValueError, "already exists"):
            cli.upload_plan(remote, VERSION, stage, False)
        missing = next(iter(files))
        value = files.pop(missing)
        with self.assertRaisesRegex(ValueError, "Partial publication"):
            cli.upload_plan(remote, VERSION, stage, True)
        files[missing] = value + b"wrong"
        with self.assertRaisesRegex(ValueError, "differ"):
            cli.upload_plan(remote, VERSION, stage, True)

    def test_apple_recovery_requires_exactly_four_missing_modules(self):
        remote = Mock()
        complete = pkg.REQUIRED - pkg.APPLE
        self.assertEqual(len(complete), 10)
        remote.check.return_value = complete, {}
        cli.gate(remote, VERSION, "macos-recovery")
        for wrong in (complete - pkg.WINDOWS, complete | {"skiko-iosarm64"}, pkg.REQUIRED):
            remote.check.return_value = wrong, {}
            with self.assertRaises(ValueError):
                cli.gate(remote, VERSION, "macos-recovery")

    def test_recovery_checks_successful_non_apple_jobs_from_same_workflow(self):
        prior = {"displayTitle": f"Voxzen {VERSION} / all", "status": "completed", "databaseId": 48}
        jobs = [{"name": name, "conclusion": "success"} for name in (
            "Publish (Linux x64 + shared artifacts)", "Publish Linux arm64 runtime", "Publish Windows runtimes")]
        with patch.object(cli.subprocess, "check_output") as command:
            command.return_value = json.dumps({"jobs": jobs})
            cli.require_recovery_source([prior], VERSION)
            with self.assertRaises(ValueError):
                cli.require_recovery_source([], VERSION)
            jobs[1]["conclusion"] = "failure"
            command.return_value = json.dumps({"jobs": jobs})
            with self.assertRaises(ValueError):
                cli.require_recovery_source([prior], VERSION)

    def test_completed_ci_is_read_back_without_new_dispatch_or_watch(self):
        result = {"displayTitle": f"Voxzen {VERSION} / all", "status": "completed",
                  "url": "existing", "databaseId": 48, "conclusion": "success"}
        with (patch.object(cli, "source", return_value=SHA),
              patch.object(cli, "matching_runs", return_value=[result]),
              patch.object(cli.subprocess, "run") as cmd, patch.object(cli, "credentials"),
              patch.object(cli, "Registry"), patch.object(cli, "verify_scope") as verify):
            cli.dispatch(VERSION, "all", True)
            result["conclusion"] = "failure"
            with self.assertRaises(ValueError):
                cli.dispatch(VERSION, "all", True)
            cmd.assert_not_called()
            verify.assert_called_once()

    def test_incomplete_supporting_files_are_not_a_complete_release(self):
        name, files = self.module()
        files.pop(next(k for k in files if k.endswith("-sources.jar")))
        with self.assertRaisesRegex(ValueError, "Partial publication"):
            FakeRegistry(files).check(VERSION, {name})
        for module in pkg.IOS:
            self.assertIn(f"{module}-{VERSION}-cinterop-uikit.klib", pkg.required_files(module, VERSION))

    def test_build_assembles_only_one_commit_and_detects_candidate_changes(self):
        targets = iter(builder.commands("/xwin"))
        seen = []

        def simulate(args, cwd=None):
            if args[0] == "git":
                self.assertEqual(args[-1], SHA)
                return
            if args[0] == "tar":
                return
            target, command = next(targets)
            self.assertEqual(args, command)
            seen.append(target)
            modules = set(pkg.IOS) if target == "ios" else {f"{pkg.RUNTIME}-{target}"}
            if target == "linux-x64":
                modules |= pkg.COMMON | pkg.LINUX_NATIVE
            for module in modules:
                folder = cwd / "skiko/build/repo" / pkg.PATH / module / VERSION
                folder.mkdir(parents=True)
                for name in pkg.required_files(module, VERSION):
                    (folder / name).write_bytes(b"fixture")

        with (patch.object(builder, "ROOT", self.root), patch.object(builder, "preflight", return_value="/xwin"),
              patch.object(builder, "run", side_effect=simulate), patch.object(builder, "check_apple"),
              patch.object(pkg, "check_module"), patch.object(builder, "linux_build",
                    side_effect=lambda work, target, args: simulate(args, work))):
            builder.build(VERSION, SHA)
            self.assertEqual(len(set(seen)), 7)
            repo, modules = builder.read_candidate(VERSION, SHA)
            self.assertEqual(set(modules), pkg.REQUIRED)
            with self.assertRaisesRegex(ValueError, "Candidate exists"):
                builder.build(VERSION, SHA)
            next(repo.rglob("*-cinterop-uikit.klib")).write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "Candidate changed"):
                builder.read_candidate(VERSION, SHA)

    def test_local_resume_no_build_or_dispatch(self):
        r = Mock()
        r.check.return_value = (set(), {})
        args = (self.root, {"module": {}})
        with (patch.object(cli.sys, "platform", "darwin"), patch.dict(cli.os.environ, {}, clear=True),
              patch.object(cli, "source", return_value=SHA), patch.object(cli, "credentials", return_value=("u", "p")),
              patch.object(cli, "Registry", return_value=r), patch.object(cli, "read_candidate", return_value=args),
              patch.object(cli, "build") as build, patch.object(cli, "run") as cmd,
              patch.object(cli, "dispatch") as dispatch):
            cli.publish_local(VERSION, True)
        build.assert_not_called()
        dispatch.assert_not_called()
        self.assertEqual(cmd.call_count, 1)
        self.assertIn("ci/voxzen-maven", cmd.call_args.args[0])
        r.verify.assert_called_once_with(VERSION, args[1])

    def test_ci_resume_does_not_dispatch_again(self):
        runs = [{"displayTitle": f"Voxzen {VERSION} / all", "url": "existing", "databaseId": 42, "status": "in_progress"}]
        with (patch.object(cli, "source", return_value=SHA),
              patch.object(cli.subprocess, "check_output", return_value=json.dumps(runs)),
              patch.object(cli.subprocess, "run") as cmd, patch.object(cli, "credentials"),
              patch.object(cli, "Registry"), patch.object(cli, "verify_scope") as verify):
            cli.dispatch(VERSION, "all", True)
        self.assertEqual(cmd.call_count, 1)
        self.assertEqual(cmd.call_args.args[0][:4], ["gh", "run", "watch", "42"])
        verify.assert_called_once()

    def test_guard_refuses_sha_drift_and_branch_mismatch(self):
        env = dict(GITHUB_EVENT_NAME="workflow_dispatch", GITHUB_REPOSITORY=pkg.REPO,
                   GITHUB_REF="refs/heads/voxzen", GITHUB_SHA=SHA)
        with (patch.dict(cli.os.environ, env), patch.object(cli, "git", return_value=SHA),
              patch.object(cli, "declared", return_value=VERSION)):
            cli.check_dispatch(VERSION, SHA, "windows-dry-run")
            with self.assertRaises(ValueError):
                cli.check_dispatch(VERSION, "b" * 40, "windows-dry-run")
            cli.os.environ["GITHUB_REF"] = "refs/heads/main"
            with self.assertRaises(ValueError):
                cli.check_dispatch(VERSION, SHA, "windows-dry-run")

    def test_sync_verifies_before_edit_preserves_other_lines_and_handles_retries(self):
        props = self.root / "gradle.properties"
        old = b"voxzen.skiko.version=0.156.1-voxzen.3\r\nother=keep\r\n"
        props.write_bytes(old)
        remote = Mock()
        remote.verify.return_value = {}
        def git(command, *args, **kwargs):
            return "maintenance" if command == "branch" else old.decode()

        with (patch.object(cli, "origin"), patch.object(cli, "git", side_effect=git),
              patch.object(cli.subprocess, "run") as resolve):
            resolve.side_effect = subprocess.CalledProcessError(1, "gradle")
            with self.assertRaises(subprocess.CalledProcessError):
                cli.sync(self.root, VERSION, remote)
            self.assertEqual(props.read_bytes(), old)
            resolve.side_effect = None
            cli.sync(self.root, VERSION, remote)
            cli.sync(self.root, VERSION, remote)
            self.assertIn("-Pvoxzen.skiko.mavenLocal=false", resolve.call_args.args[0])
            self.assertIn("-Pbuildkonfig.flavor=debugSteam", resolve.call_args.args[0])
            self.assertEqual(props.read_bytes(), old.replace(b"voxzen.3", b"voxzen.4"))
            self.assertEqual(remote.verify.call_count, 3)
            props.write_bytes(old.replace(b"voxzen.3", b"voxzen.8"))
            with self.assertRaisesRegex(ValueError, "Existing Skiko"):
                cli.sync(self.root, VERSION, remote)

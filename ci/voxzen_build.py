"""Build release publications on an Apple Silicon Mac. No GitHub Actions or upload."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

from voxzen_packages import APPLE, IOS, RUNTIME, PATH, require, staged

ROOT = Path(__file__).resolve().parents[1]
GRADLE = ["./gradlew", "-p", "skiko", "--no-daemon", "--stacktrace",
          "-Pdeploy.release=true", "-Pskiko.awt.enabled=true"]
IOS_FLAGS = ["-Pskiko.native.ios.arm64.enabled=true",
             "-Pskiko.native.ios.simulatorArm64.enabled=true"]
IOS_TASKS = ["IosArm64", "IosSimulatorArm64"]


def run(args, cwd=ROOT, extra=None):
    env = os.environ.copy()
    for key in ("GITHUB_TOKEN", "GH_TOKEN", "VOXZEN_UPLOAD_TOKEN", "VOXZEN_VERIFIED_UPLOAD",
                "SKIA_VERSION", "SKIA_TARGET", "SKIA_DIR"):
        env.pop(key, None)
    subprocess.run(args, cwd=cwd, env={**env, **(extra or {})}, check=True)


def publication(name):
    return f":publish{name}PublicationToBuildRepoRepository"


def commands(sdk):
    yield "ios", GRADLE + [*IOS_FLAGS, *map(publication, IOS_TASKS)]
    for target in ("macos", "windows", "linux"):
        for arch in ("x64", "arm64"):
            args = GRADLE + [f"-Pskiko.arch={arch}"]
            if target == "windows":
                args.append(f"-Pskiko.windows.crossRoot={sdk}")
            if target == "linux" and arch == "x64":
                # Root metadata must reference only the shipped KLIBs. Xcode builds the iOS pair.
                args.extend(["-Pskiko.native.linux.enabled=true", *IOS_FLAGS, ":publishToBuildRepo"])
                for ios in IOS_TASKS:
                    args.extend(["-x", publication(ios)])
            else:
                args.append(publication(f"SkikoJvmRuntime{target.capitalize()}{arch.capitalize()}"))
            yield f"{target}-{arch}", args


def preflight():
    require(sys.platform == "darwin" and platform.machine() == "arm64",
            "Run local builds with native arm64 Python on an Apple Silicon Mac")
    for tool in ("git", "java", "xcrun", "docker", "clang-cl", "lld-link", "llvm-nm", "llvm-objcopy", "tar"):
        require(shutil.which(tool), f"Missing build tool: {tool}")
    developer = Path(os.getenv("DEVELOPER_DIR", "/Applications/Xcode.app/Contents/Developer"))
    require(developer.is_absolute() and (developer / "Platforms").is_dir(),
            "Set DEVELOPER_DIR to a full Xcode installation with Platforms")
    sdk = Path(os.environ.get("SKIKO_XWIN_ROOT", "")).expanduser()
    jdk = Path(os.environ.get("SKIKO_WINDOWS_JDK", ""))
    require(sdk.is_absolute() and " " not in str(sdk), "Set SKIKO_XWIN_ROOT to an absolute xwin splat path without spaces")
    require(jdk.is_absolute() and " " not in str(jdk) and (jdk / "include/win32/jni_md.h").is_file()
            and (jdk / "include/jni.h").is_file(), "Set SKIKO_WINDOWS_JDK to a Windows JDK path without spaces")
    require((sdk / "sdk/include/winrt").is_dir() and (sdk / "sdk/include/ucrt").is_dir(),
            "Missing xwin winrt or ucrt headers")
    for file in ("crt/include/vector", "sdk/include/um/d3d12.h", "sdk/include/shared/dxgi.h"):
        require((sdk / file).is_file(), f"Missing xwin header: {file}")
    for abi in ("x86_64", "aarch64"):
        for sub, lib in (("crt/lib", "libcmt.lib"), ("sdk/lib/um", "d3d12.lib"), ("sdk/lib/ucrt", "libucrt.lib")):
            folder = sdk / sub / abi
            require(folder.is_dir() and any(p.name.lower() == lib and p.is_file() for p in folder.iterdir()),
                    f"Missing xwin {sub}/{abi}/{lib}")
    for target in ("macosx", "iphoneos", "iphonesimulator"):
        run(["xcrun", "--sdk", target, "--show-sdk-path"])
    docker_os = subprocess.check_output(["docker", "info", "--format", "{{.OSType}}"], text=True).strip()
    require(docker_os == "linux", "Docker must run Linux containers")
    return sdk


def linux_build(work, target, args):
    cpu = {"linux-x64": "amd64", "linux-arm64": "arm64"}[target]
    image = f"skiko-voxzen-compat:{cpu}"
    machine = ["--platform", f"linux/{cpu}"]
    run(["docker", "build", *machine, "--target", "desktop", "-t", image, "skiko/docker/linux-compat"], work)
    # Docker Desktop runs both architectures locally. Keep host credentials and Gradle home out.
    run(["docker", "run", "--rm", *machine, "-v", f"{work}:/workspace",
         "-v", f"skiko-voxzen-gradle-{cpu}:/gradle-cache", "-e", "GRADLE_USER_HOME=/gradle-cache",
         "-w", "/workspace", image, *args], work)


def check_apple(repo, version):
    run([sys.executable, "-B", ".github/scripts/verify-ios-klibs.py", repo, version])


def candidate(version, commit):
    return ROOT / "skiko/build/voxzen-releases" / f"{version}-{commit}"


def read_candidate(version, commit):
    path = candidate(version, commit)
    manifest = json.loads((path / "manifest.json").read_bytes())
    require(manifest["version"] == version and manifest["commit"] == commit and manifest["builder"] == "mac",
            "Candidate version, commit or builder differs")
    repo = path / "repo"
    require(staged(repo, version) == manifest["modules"], "Candidate changed after validation")
    check_apple(repo, version)
    return repo, manifest["modules"]


def build(version, commit):
    sdk = preflight()
    destination = candidate(version, commit)
    require(not destination.exists(), f"Candidate exists, inspect and use --resume: {destination}")
    destination.parent.mkdir(parents=True, exist_ok=True)
    # Build the pinned tree, never the user's uncommitted files or a previous build/repo.
    with tempfile.TemporaryDirectory(dir=destination.parent) as staging, tempfile.TemporaryDirectory() as tmp:
        scratch = Path(tmp).resolve()
        require(" " not in str(scratch), "Set TMPDIR to a path without spaces for native tool argument files")
        archive = scratch / "source.tar"
        run(["git", "archive", "--format=tar", "-o", archive, commit])
        payload = Path(staging) / "payload"
        repo = payload / "repo"
        for target, args in commands(sdk):
            print(f"Building {target} from {commit}", flush=True)
            with tempfile.TemporaryDirectory(dir=scratch) as folder:
                work = Path(folder)
                run(["tar", "-xf", archive], work)
                if target.startswith("linux-"):
                    linux_build(work, target, args)
                else:
                    run(args, work)
                result = work / "skiko/build/repo"
                if target == "ios":
                    check_apple(result, version)
                for module in (result / PATH).iterdir():
                    src = module / version
                    if not src.is_dir():
                        continue
                    require((target == "ios" and module.name in IOS)
                            or (target == "linux-x64" and module.name not in APPLE)
                            or module.name == f"{RUNTIME}-{target}", f"Unexpected {target} output: {module.name}")
                    shutil.copytree(src, repo / PATH / module.name / version)
        manifest = dict(version=version, commit=commit, builder="mac", modules=staged(repo, version))
        (payload / "manifest.json").write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
        # Expose a candidate only after all seven builds and integrity checks succeeded.
        payload.rename(destination)
    print("Verified candidate:", destination)

"""Checks shared by the Mac publisher, CI and the Voxzen dependency upgrade."""
import base64
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import struct
import tempfile
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from xml.etree import ElementTree
from zipfile import ZipFile

REPO = "zeshipalace/skiko"
GROUP = "org.jetbrains.skiko"
PATH = Path("org/jetbrains/skiko")
RUNTIME = "skiko-awt-runtime"
DESKTOP = {f"{RUNTIME}-{os_}-{arch}": (os_, arch)
           for os_ in ("linux", "macos", "windows") for arch in ("x64", "arm64")}
IOS = {"skiko-iosarm64": "ios_arm64", "skiko-iossimulatorarm64": "ios_simulator_arm64"}
COMMON = {"skiko", "skiko-awt", RUNTIME, RUNTIME + "-all"}
WINDOWS = {m for m, (os_, _) in DESKTOP.items() if os_ == "windows"}
APPLE = set(IOS) | {m for m, (os_, _) in DESKTOP.items() if os_ == "macos"}
LINUX_NATIVE = {"skiko-linuxx64", "skiko-linuxarm64"}
REQUIRED = COMMON | set(DESKTOP) | set(IOS) | LINUX_NATIVE
VERSION = re.compile(r"\d+(?:\.\d+)+-voxzen\.[1-9]\d*")


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def digest(path):
    with path.open("rb") as source:
        h = sha256()
        for block in iter(lambda: source.read(1024 * 1024), b""):
            h.update(block)
        return h.hexdigest()


def primary(module):
    if module == RUNTIME:
        return ".module"
    if module in IOS or module in LINUX_NATIVE:
        return ".klib"
    return ".jar"


def required_files(module, version):
    suffixes = {".pom", primary(module), "-javadoc.jar"}
    if module != RUNTIME:
        suffixes.add("-sources.jar")
    if module == "skiko":
        suffixes.add("-kotlin-tooling-metadata.json")
    if module in IOS:
        suffixes.update(("-cinterop-uikit.klib", "-metadata.jar"))
    if module in ("skiko", "skiko-awt") or primary(module) == ".klib":
        suffixes.add(".module")
    return [f"{module}-{version}{suffix}" for suffix in sorted(suffixes)]


def check_native(archive, os_, arch):
    suffix = {"windows": ".dll", "macos": ".dylib", "linux": ".so"}[os_]
    name = ("" if os_ == "windows" else "lib") + f"skiko-{os_}-{arch}{suffix}"
    binary = archive.read(name)
    require(archive.read(name + ".sha256").decode().strip().lower() == sha256(binary).hexdigest(),
            f"Native checksum mismatch: {name}")
    if os_ == "windows":
        pe = struct.unpack_from("<I", binary, 60)[0]
        valid = (binary[:2] == b"MZ" and binary[pe:pe+4] == b"PE\0\0" and
                 struct.unpack_from("<H", binary, pe+4)[0] == (0x8664 if arch == "x64" else 0xaa64))
        require(b"Java_org_jetbrains_skiko_renderer_Direct3DRenderer_createDirectXDevice" in binary,
                f"Missing Direct3D JNI: {name}")
    elif os_ == "linux":
        valid = (binary[:6] == b"\x7fELF\x02\x01" and
                 struct.unpack_from("<H", binary, 18)[0] == (62 if arch == "x64" else 183))
    else:
        valid = (binary[:4] == b"\xcf\xfa\xed\xfe" and
                 struct.unpack_from("<I", binary, 4)[0] == (0x1000007 if arch == "x64" else 0x100000c))
    require(valid, f"Wrong native architecture: {name}")


def check_module(folder, module, version):
    stem = f"{module}-{version}"
    for name in required_files(module, version):
        require((folder / name).is_file() and (folder / name).stat().st_size, f"Missing {name}")
    pom = ElementTree.parse(folder / (stem + ".pom")).getroot()
    identity = [pom.findtext("{*}" + element) for element in ("groupId", "artifactId", "version")]
    require(identity == [GROUP, module, version], f"Unexpected POM: {module}")
    meta = folder / (stem + ".module")
    if meta.is_file():
        doc = json.loads(meta.read_bytes())
        require(doc["component"]["group"] == GROUP and doc["component"]["version"] == version
                and doc["variants"], f"Wrong Gradle metadata: {module}")
        if module == RUNTIME:
            targets = {dep["module"] for v in doc["variants"] for dep in v.get("dependencies", [])
                       if dep["group"] == GROUP and dep["version"].get("requires") == version}
            require(set(DESKTOP) <= targets, "Runtime metadata does not cover all six targets")
        for variant in doc["variants"]:
            for ref in variant.get("files", []):
                name = ref["url"]
                require(name.startswith(stem) and "/" not in name and "\\" not in name
                        and (folder / name).is_file() and ref["sha256"] == digest(folder / name),
                        f"Metadata mismatch: {module} {name}")
    if module == RUNTIME:
        return
    with ZipFile(folder / (stem + primary(module))) as archive:
        require(archive.testzip() is None, f"Corrupt archive: {module}")
        if module in DESKTOP:
            check_native(archive, *DESKTOP[module])
        elif module == "skiko-awt":
            require("org/jetbrains/skiko/renderer/Direct3DRenderer.class" in archive.namelist(),
                    "Missing AWT renderer")
        elif module in IOS:
            prefix = f"default/targets/{IOS[module]}/included/"
            libs = [n for n in archive.namelist() if n.startswith(prefix)]
            require(prefix + "libskia.a" in libs and any("native-bridges-" in n for n in libs),
                    f"Missing Apple native archives: {module}")


def staged(repo, version, modules=REQUIRED):
    """Only include files actually deployed by the Maven uploader, never Maven metadata/checksums."""
    root = repo / PATH
    found = {p.name for p in root.iterdir() if (p / version).is_dir()}
    require(modules <= found, f"Incomplete stage: {sorted(modules - found)}")
    results = {}
    for module in sorted(found):
        require(module in REQUIRED, f"Unexpected module: {module}")
        folder = root / module / version
        check_module(folder, module, version)
        files = {}
        for f in sorted(folder.iterdir()):
            if f.suffix in (".md5", ".sha1", ".sha256", ".sha512"):
                continue
            require(not f.is_symlink() and f.is_file() and
                    re.fullmatch(re.escape(f"{module}-{version}") + r"(?:-[\w-]+)?\.(jar|klib|pom|module|json)", f.name),
                    f"Unexpected artifact: {f.name}")
            files[f.name] = digest(f)
        results[module] = files
    return results


def credentials():
    user, token = os.getenv("GITHUB_ACTOR"), os.getenv("GITHUB_TOKEN")
    if not (user and token):
        props = Path(os.getenv("GRADLE_USER_HOME", Path.home() / ".gradle")) / "gradle.properties"
        if props.is_file():
            fields = dict(re.findall(r"^(gpr\.(?:user|key))[ \t]*=[ \t]*(\S+)", props.read_text(encoding="utf-8"), re.M))
            user, token = fields.get("gpr.user"), fields.get("gpr.key")
    require(user and token, "Set GITHUB_ACTOR / GITHUB_TOKEN or user Gradle gpr.user / gpr.key")
    return user, token


class Registry:
    def __init__(self, auth):
        self.auth = auth

    def fetch(self, relative, path):
        url = f"https://maven.pkg.github.com/{REPO}/{PATH.as_posix()}/{relative}"
        req = Request(url)
        encoded = base64.b64encode(":".join(self.auth).encode()).decode()
        req.add_unredirected_header("Authorization", "Basic " + encoded)
        try:
            with urlopen(req, timeout=180) as response, path.open("wb") as out:
                while block := response.read(1024 * 1024):
                    out.write(block)
            return True
        except HTTPError as exc:
            if exc.code == 404:
                return False
            raise ValueError(f"GitHub Packages HTTP {exc.code} for {relative}") from None

    def versions(self):
        """The AWT index is a discovery aid, never proof of a complete release."""
        with tempfile.TemporaryDirectory() as directory:
            metadata = Path(directory) / "index.xml"
            require(self.fetch("skiko-awt/maven-metadata.xml", metadata),
                    "Cannot establish read access to the existing registry")
            index = ElementTree.parse(metadata).getroot()
            require(index.findtext("artifactId") == "skiko-awt", "Unexpected registry response")
            return [e.text for e in index.findall("versioning/versions/version") if VERSION.fullmatch(e.text or "")]

    def check(self, version, modules=REQUIRED, expected=None, *, presence_only=False):
        """Missing, complete and partial are distinct. Never treat an auth/network error as absence."""
        require(VERSION.fullmatch(version), "Invalid Skiko version")
        indexed = self.versions()
        if presence_only and "skiko-awt" in modules:
            require(version not in indexed, f"{version} already exists in the AWT index")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)

            def read_module(module):
                folder = root / module
                folder.mkdir()
                wanted = expected[module] if expected is not None else required_files(module, version)
                prefix = f"{module}/{version}/"
                present = {}
                for name in wanted:
                    if self.fetch(prefix + name, folder / name):
                        require(not presence_only, f"{module} {version} already exists; inspect before recovery")
                        actual = digest(folder / name)
                        if expected is not None:
                            require(actual == wanted[name], f"Published bytes differ: {name}")
                        present[name] = actual
                if present:
                    require(len(present) == len(wanted), f"Partial publication: {module}, missing {sorted(set(wanted)-set(present))}")
                    check_module(folder, module, version)
                return module, present

            with ThreadPoolExecutor(max_workers=4) as pool:
                hashes = {m: files for m, files in pool.map(read_module, sorted(modules)) if files}
            return set(hashes), hashes

    def verify(self, version, expected=None):
        modules = set(expected) if expected is not None else REQUIRED
        done, hashes = self.check(version, modules, expected)
        require(modules == done, f"Missing publications: {sorted(modules-done)}")
        return hashes

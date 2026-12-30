"""Audit the packaged payload and requirements after the distribution build."""

import email
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def unpack(path, root):
    if path.suffix in {".deb", ".ipk"}:
        if path.suffix == ".deb":
            control = subprocess.check_output(["dpkg-deb", "-f", path])
            subprocess.run(["dpkg-deb", "-x", path, root], check=True)
        else:
            archive = subprocess.check_output(["tar", "xOzf", path, "./control.tar.gz"])
            control = subprocess.check_output(["tar", "xOzf", "-", "./control"], input=archive)
            data = subprocess.check_output(["tar", "xOzf", path, "./data.tar.gz"])
            subprocess.run(["tar", "xzf", "-", "-C", root], check=True, input=data)

        info = email.message_from_bytes(control)
        name, version, arch = info["Package"], info["Version"], info["Architecture"]
        requires = re.split(r",\s*", info.get("Depends", ""))
    elif path.suffix == ".rpm":
        fmt = "%{NAME} %{VERSION}-%{RELEASE} %{ARCH}"
        name, version, arch = subprocess.check_output(["rpm", "-qp", "--qf", fmt, path], text=True).split()
        requires = subprocess.check_output(["rpm", "-qp", "--requires", path], text=True).splitlines()
        modes = subprocess.check_output(["rpm", "-qp", "--qf", "[%{FILEMODES:perms} %{FILENAMES}\n]", path], text=True)
        for entry in modes.splitlines():
            if entry.startswith("d") and (entry[5] == "w" or entry[8] == "w"):
                raise SystemExit(f"Unexpected writable package directory: {entry}")
        data = subprocess.check_output(["rpm2cpio", path])
        subprocess.run(["cpio", "--quiet", "-id", "--no-absolute-filenames"], cwd=root, input=data, check=True)
    else:
        apk = sdk / "staging_dir/host/bin/apk"
        info = json.loads(subprocess.check_output([apk, "adbdump", "--format", "json", path]))["info"]
        name, version, arch = info["name"], info["version"], info["arch"]
        requires = info["depends"]
        subprocess.run([apk, "extract", "--allow-untrusted", "--no-chown", "--destination", root, path], check=True)

    if version != expected_version or arch != target["arch"]:
        raise SystemExit(f"Unexpected package identity: {name} {version} {arch}")

    return name, requires


def check_sdk(root):
    export, = (root / "usr").rglob("AISuiteTargets.cmake")
    targets = export.read_text()
    components = {"snodec-" + component for component in re.findall(r"snodec::([-a-z0-9]+)", targets)}
    if not components or not (root / "usr/include/aisuite/ai/openai/codex/frontend/AutonomousController.h").is_file():
        raise SystemExit("Missing C++ SDK dependencies or controller API")
    if not (root / "usr/share/aisuite/npm/aisuite-frontend.tgz").is_file():
        raise SystemExit("Missing frontend SDK")
    for archive in ("libai-openai-codex.a", "libai-http-streaming.a", "libai-anthropic.a"):
        library, = (root / "usr").rglob(archive)
        if not library.stat().st_size:
            raise SystemExit(f"Empty SDK archive: {archive}")
    if sdk and (str(sdk) in targets or any(os.fsencode(sdk) in lib.read_bytes() for lib in (root / "usr/lib").glob("libai-*.a"))):
        raise SystemExit("The CMake exports or static archives embed the SDK path")

    return components


target = json.loads(os.environ["TARGET_JSON"])
family = target["family"]
sdk = Path(os.environ["SDK_DIR"]) if family in {"ipk", "apk"} else None
framework, = [item for item in json.loads(os.environ["DEPENDENCIES_JSON"]) if item["package"] == "snodec"]
version = f"{framework['version']}-{framework['revision']}"
if sdk:
    pin = f"={framework['version']}-r{framework['revision']}"
else:
    pin = f"={version}~{target['codename']}" if family == "deb" else f"={version}.{target['disttag']}"

cache = sdk / "tmp/aisuite.cache" if sdk else Path(sys.argv[1]) / "CMakeCache.txt"
enabled = {line.split(":", 1)[0] for line in cache.read_text().splitlines() if line.endswith(":BOOL=ON")}
options = (Path(__file__).parents[1] / "openwrt/Config.in").read_text()
required = set(re.findall(r"^config (\w+)", options, re.MULTILINE))
required.add("AISUITE_BUILD_APPS")
if not sdk:
    required.add("BUILD_PACKAGING_TESTS")
if "BUILD_DEVELOPMENT_TESTS" in enabled or (sdk and "BUILD_PACKAGING_TESTS" in enabled):
    raise SystemExit("Unexpected test suite enabled in distribution build")
if missing := required - enabled:
    raise SystemExit(f"Missing distribution features in {cache}: {sorted(missing)}")

expected_version = os.environ["PACKAGE_VERSION"] + ("-r" if sdk else "-") + os.environ["PACKAGE_RELEASE"]
packages = {}
for path in Path(os.environ["OUTPUT_DIR"]).glob("*." + family):
    with tempfile.TemporaryDirectory(dir=sdk / "tmp" if sdk else None) as directory:
        root = Path(directory)
        name, requires = unpack(path, root)
        packages[name] = requires
        files = [p for p in (root / "usr").rglob("*") if p.is_file() and not p.is_symlink()
                 and (p.parent.name == "bin" or ".so" in p.suffixes)]
        dynamic = subprocess.check_output(["readelf", "-d", *files], text=True, env=dict(os.environ, LC_ALL="C")) if files else ""
        if sdk and any(os.fsencode(sdk) in file.read_bytes() for file in files):
            raise SystemExit(f"{name} embeds the SDK path")
        modules = set(re.findall(r"\(NEEDED\).*?\[lib(snodec-[-a-z0-9]+)\.so\.", dynamic))
        if name == "aisuite-dev":
            modules = check_sdk(root)
            source = Path(os.environ["SOURCE_DIR"]) / "tests/consumer"
            build = root / "consumer"
            subprocess.run(["cmake", "-S", source, "-B", build, "-DCMAKE_BUILD_TYPE=Release",
                            f"-DCMAKE_PREFIX_PATH={root / 'usr'}"], check=True)
            subprocess.run(["cmake", "--build", build], check=True)
            subprocess.run(["ctest", "--test-dir", build, "--no-tests=error", "--output-on-failure"], check=True)
            if any(module.startswith("snodec-http-") for module in modules):
                if ("libmagic-dev" if family == "deb" else "file-devel") not in requires:
                    raise SystemExit("The exported HTTP targets require the libmagic linker name")
        elif {p.name for p in files} != {"codex-bridge", "codex-controller"} or "snodec-net-rc-stream-legacy" not in modules:
            raise SystemExit("Missing bridge, controller or RFCOMM transport")

        actual = sorted(re.sub(r"[()\s]", "", dep) for dep in requires if dep.startswith("snodec"))
        expected = sorted(module + pin for module in modules)
        if actual != expected:
            raise SystemExit(f"{name} requires {actual}, expected {expected}")

if sdk:
    staging, = (sdk / "staging_dir").glob("target-*")
    check_sdk(staging)

if packages.keys() != ({"aisuite"} if sdk else {"aisuite", "aisuite-dev"}):
    raise SystemExit("Incomplete runtime and SDK package set")

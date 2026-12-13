# SPDX-License-Identifier: Apache-2.0
"""Packages an SDK that tools/build_sdk.py built, tested and published, and verifies a
package by unpacking it into a new directory and consuming it there.

The package is the published SDK unchanged, plus share/OpenObjectAudio/package with the
source revision, ABI, configuration, platform, dependency manifest, license files and a
SHA-256 for every file. The same SDK always gives the same archive bytes.
"""
from __future__ import annotations

import gzip
import hashlib
import io
import json
import os
import posixpath
from pathlib import Path, PurePosixPath
import re
import secrets
import shutil
import stat
import subprocess
import sys
import tarfile
import time
import zipfile

import build_sdk
from build_sdk import BuildError, digest_file

SCHEMA = 1
PACKAGE_DIR = "share/OpenObjectAudio/package"
METADATA = f"{PACKAGE_DIR}/package.json"
CHECKSUMS = f"{PACKAGE_DIR}/SHA256SUMS"
README = f"{PACKAGE_DIR}/README.md"
EXAMPLES = "share/OpenObjectAudio/examples"
LICENSE_DIRS = ("share/OpenObjectAudio/licenses/", "share/OpenObjectAudio/cli-licenses/")
FORMATS = {"tar.gz": ".tar.gz", "zip": ".zip"}
# Environment that makes CMake, the loader or Python find something other than the
# unpacked package.
SEARCH_VARIABLES = ("CMAKE_PREFIX_PATH", "CMAKE_INCLUDE_PATH", "CMAKE_LIBRARY_PATH", "CMAKE_PROGRAM_PATH",
                    "CMAKE_FRAMEWORK_PATH", "CMAKE_APPBUNDLE_PATH", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR",
                    "PYTHONPATH", "PYTHONHOME", "PYTHONSTARTUP", "PYTHONUSERBASE")
SEARCH_PREFIXES = ("LD_", "DYLD_", "OOA_", "OPENOBJECTAUDIO")
# ZIP times start in 1980.
ZIP_EPOCH = 315532800


def platform_tag(summary: dict) -> str:
    system = {"darwin": "macos"}.get(summary["system"].lower(), summary["system"].lower())
    machine = {"amd64": "x86_64", "x64": "x86_64"}.get(summary["machine"].lower(), summary["machine"].lower())
    return f"{system}-{machine}"


def header_abi(header: Path) -> dict:
    text = header.read_text()
    found = {part: re.search(rf"#define OOA_ABI_{part.upper()} (\d+)u?\b", text) for part in ("major", "minor")}
    if not all(found.values()):
        raise BuildError(f"no OOA_ABI_MAJOR/OOA_ABI_MINOR in {header}")
    return {part: int(match.group(1)) for part, match in found.items()}


def forbidden_roots(labelled: dict[str, list[str]]) -> list[tuple[str, bytes]]:
    """Byte strings that would place a file on the build machine: each absolute path as
    written natively, with forward slashes, and escaped as in JSON."""
    needles = []
    for label, paths in labelled.items():
        for raw in paths:
            if not raw:
                continue
            path = Path(raw)
            for form in {str(path), path.as_posix(), str(path).replace("\\", "\\\\")}:
                # A filesystem root or a drive is no evidence of anything.
                if len(form.strip("/\\:")) > 3:
                    needles.append((label, form.encode()))
    return needles


def scan(files: dict[str, Path], needles: list[tuple[str, bytes]]) -> tuple[list[dict], list[dict]]:
    """Files that contain a build-machine path: text files (no NUL byte), where a path
    is configuration a consumer would follow, and binaries, where it is a string a
    compiler or a dependency's build embedded."""
    text, binary = [], []
    for relative, path in sorted(files.items()):
        data = path.read_bytes()
        labels = sorted({label for label, needle in needles if needle in data})
        if labels:
            (binary if b"\0" in data[:8192] else text).append({"file": relative, "roots": labels})
    return text, binary


def read_report(args) -> tuple[dict, Path]:
    name = f"{args.config}-release"
    tree = (args.build / name).resolve()
    path = tree / "ooa-sdk-build.json"
    try:
        report = json.loads(path.read_text())
    except (OSError, ValueError) as error:
        raise BuildError(f"cannot read the build report {path}: {error}") from error
    if report.get("tool") != "build_sdk" or report.get("status") != "ok":
        raise BuildError(f"{path} does not record a completed build")
    if (report.get("config"), report.get("variant")) != (args.config, "release"):
        raise BuildError(f"{path} records {report.get('config')}-{report.get('variant')}, not {name}")
    if report.get("tests") != "passed":
        raise BuildError(f"{path} records a build whose tests did not run; build it again without --skip-tests")
    if "installed" not in report or "revision" not in report:
        raise BuildError(f"{path} predates packaging; build the SDK again")
    sdk = (args.install / name).resolve()
    if Path(report["install"]).resolve() != sdk:
        raise BuildError(f"{path} published its SDK at {report['install']}, not {sdk}")
    if build_sdk.tree_listing(sdk) != report["installed"]:
        raise BuildError(f"{sdk} changed after it was built and tested; build it again")
    return report, sdk


def readme(metadata: dict, archive: str) -> str:
    features = ", ".join(f"`{name}`" for name in metadata["features"]) or "无（不含可选模块）"
    source = metadata["source"]
    commit = source["commit"] or "未知"
    return f"""# OpenObjectAudio {metadata["version"]} SDK（{metadata["configuration"]}，{metadata["platform_tag"]}）

| 项 | 值 |
| --- | --- |
| 源码提交 | `{commit}`{"（构建时工作树有未提交改动）" if source["dirty"] else ""} |
| C ABI | {metadata["abi"]["major"]}.{metadata["abi"]["minor"]} |
| 构建配置 | `{metadata["configuration"]}`，Release |
| 可用模块 | {features} |
| 平台 | {metadata["platform"]["system"]} {metadata["platform"]["machine"]}，{metadata["platform"].get("generator") or "—"} |

`package.json` 记录以上信息、链接进库的依赖版本与归档摘要（与 `share/OpenObjectAudio/licenses/manifest.json` 相同）、全部许可与来源文件，以及构建所用材料的 SHA-256。`SHA256SUMS` 列出包内每个普通文件的 SHA-256，符号链接及其目标记在 `package.json`。

## 安装

把 `{archive}` 解压到任意目录，前缀可以迁移，不依赖构建机的路径。在解压出的顶层目录核对文件：

```sh
sha256sum -c {CHECKSUMS}
```

## 在 CMake 工程中使用

```cmake
find_package(OpenObjectAudio {metadata["version"]} EXACT CONFIG REQUIRED)
target_link_libraries(app PRIVATE OOA::ooa)
```

配置时用 `-DCMAKE_PREFIX_PATH=/path/to/{metadata["name"]}` 指向解压目录。`{EXAMPLES}` 是可以直接构建的 C 示例工程，`ooa_c_capabilities` 打印头文件与所装库的 ABI、库版本和可用模块：

```sh
cmake -S /path/to/{metadata["name"]}/{EXAMPLES} -B /tmp/ooa-examples \\
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=/path/to/{metadata["name"]}
cmake --build /tmp/ooa-examples --config Release
/tmp/ooa-examples/ooa_c_capabilities
```

Windows 上示例工程把 `ooa.dll` 复制到程序旁；多配置生成器的程序在 `Release` 子目录中。

## 在 Python 中使用

```sh
PYTHONPATH=/path/to/{metadata["name"]}/share/OpenObjectAudio/python python3 -c \\
  "import ooa; print(ooa.Library.from_prefix('/path/to/{metadata["name"]}').capability_report())"
```

## 许可

OpenObjectAudio 以 Apache-2.0 许可发布。链接进库的第三方组件的许可文本、版本与来源记录在 `share/OpenObjectAudio/licenses`，CLI 另用的组件在 `share/OpenObjectAudio/cli-licenses`。
"""


def archive_entries(entries: dict[str, tuple[str, object]], stem: str) -> list[tuple[str, str, object]]:
    """(name, kind, payload) for every entry under the top directory, directories first
    within their parent, sorted by path, with every parent directory present."""
    directories = {""}
    for relative in entries:
        parent = PurePosixPath(relative).parent
        while str(parent) != ".":
            directories.add(parent.as_posix())
            parent = parent.parent
    rows = [(f"{stem}/{d}/" if d else f"{stem}/", "dir", None) for d in directories]
    rows += [(f"{stem}/{relative}", kind, payload) for relative, (kind, payload) in entries.items()]
    return sorted(rows, key=lambda row: row[0].rstrip("/"))


def file_bytes(payload) -> bytes:
    return payload if isinstance(payload, bytes) else Path(payload).read_bytes()


def file_mode(payload) -> int:
    if isinstance(payload, bytes):
        return 0o644
    return 0o755 if os.stat(payload).st_mode & 0o111 else 0o644


def write_tar(target: Path, rows, mtime: int) -> None:
    with target.open("wb") as raw:
        # No name and a zero time in the gzip header, so the bytes depend on the content alone.
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=9, mtime=0) as compressed:
            with tarfile.open(fileobj=compressed, mode="w", format=tarfile.PAX_FORMAT) as tar:
                for name, kind, payload in rows:
                    info = tarfile.TarInfo(name.rstrip("/"))
                    info.mtime, info.uid, info.gid, info.uname, info.gname = mtime, 0, 0, "", ""
                    if kind == "dir":
                        info.type, info.mode = tarfile.DIRTYPE, 0o755
                        tar.addfile(info)
                    elif kind == "symlink":
                        info.type, info.mode, info.linkname = tarfile.SYMTYPE, 0o777, payload
                        tar.addfile(info)
                    else:
                        data = file_bytes(payload)
                        info.size, info.mode = len(data), file_mode(payload)
                        tar.addfile(info, io.BytesIO(data))


def write_zip(target: Path, rows, mtime: int) -> None:
    stamp = time.gmtime(max(mtime, ZIP_EPOCH))[:6]
    with zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, kind, payload in rows:
            if kind == "symlink":
                raise BuildError(f"ZIP packages cannot hold the symbolic link {name}; use --format tar.gz")
            info = zipfile.ZipInfo(name, stamp)
            info.create_system = 3  # Unix permission bits in external_attr.
            if kind == "dir":
                info.external_attr = (stat.S_IFDIR | 0o755) << 16 | 0x10
                archive.writestr(info, b"")
            else:
                info.external_attr = (stat.S_IFREG | file_mode(payload)) << 16
                info.compress_type = zipfile.ZIP_DEFLATED
                archive.writestr(info, file_bytes(payload))


def package(args) -> int:
    report, sdk = read_report(args)
    output = args.output.resolve()
    roots = {"source": [str(build_sdk.ROOT)], "cache": [report["paths"]["cache"]],
             "build": [report["paths"]["build"]], "install": [str(Path(report["install"]).parent)],
             "materials": report["paths"].get("materials", [])}
    for label, paths in roots.items():
        for path in paths:
            if path and build_sdk.contains(Path(path).resolve(), output):
                raise BuildError(f"--output {output} lies in the {label} directory {path}")
    revision = report["revision"]
    if not revision.get("commit") or revision.get("dirty") is not False:
        if not args.allow_dirty:
            raise BuildError("the SDK was built from a source tree with uncommitted changes, or outside Git; "
                             "commit them or pass --allow-dirty")
    listing = report["installed"]
    clash = [path for path in listing["files"] if path.startswith(PACKAGE_DIR + "/")]
    if clash:
        raise BuildError(f"the SDK already holds {PACKAGE_DIR}: {clash[0]}")
    manifest = json.loads((sdk / "share/OpenObjectAudio/licenses/manifest.json").read_text())
    version = manifest["OpenObjectAudio"]["version"]
    abi = header_abi(sdk / "include/ooa/ooa.h")
    tag = platform_tag(report["platform"])
    commit = revision.get("commit")
    label = f"g{commit[:12]}" if commit else "unversioned"
    if revision.get("dirty") is not False:
        label += "-dirty"
    stem = f"openobjectaudio-{version}-{label}-{args.config}-{tag}"
    files = {relative: sdk / relative for relative in listing["files"]}

    text_leaks, binary_leaks = scan(files, forbidden_roots(roots))
    if text_leaks:
        raise BuildError("SDK files name build-machine directories: "
                         + "; ".join(f"{leak['file']} ({', '.join(leak['roots'])})" for leak in text_leaks[:20]))

    metadata = {
        "schema": SCHEMA,
        "name": stem,
        "project": "OpenObjectAudio",
        "version": version,
        "abi": abi,
        "source": {key: revision.get(key) for key in ("commit", "dirty", "commit_time")},
        "configuration": args.config,
        "build_type": "Release",
        "features": list(build_sdk.CONFIG_FEATURES[args.config]),
        "platform_tag": tag,
        "platform": report["platform"],
        "dependencies": manifest,
        "licenses": sorted(path for path in listing["files"] if path.startswith(LICENSE_DIRS)),
        "materials": {name: entry["sha256"] for name, entry in sorted(report.get("materials", {}).items())},
        "examples": EXAMPLES if any(path.startswith(EXAMPLES + "/") for path in listing["files"]) else None,
        "symlinks": listing["symlinks"],
        # Strings in binaries (from a compiler or a dependency's own build) that name a
        # directory of the build machine; nothing reads them to find files.
        "build_paths_in_binaries": binary_leaks,
    }
    extras = {METADATA: (json.dumps(metadata, indent=2, sort_keys=True) + "\n").encode()}
    archive_name = stem + FORMATS[args.format]
    extras[README] = readme(metadata, archive_name).encode()
    digests = {**listing["files"], **{path: hashlib.sha256(data).hexdigest() for path, data in extras.items()}}
    extras[CHECKSUMS] = "".join(f"{digests[path]}  {path}\n" for path in sorted(digests)).encode()

    entries = {relative: ("file", path) for relative, path in files.items()}
    entries.update({relative: ("symlink", target) for relative, target in listing["symlinks"].items()})
    entries.update({relative: ("file", data) for relative, data in extras.items()})
    rows = archive_entries(entries, stem)
    mtime = revision.get("commit_time") or 0
    output.mkdir(parents=True, exist_ok=True)
    partial = output / f".{archive_name}.partial-{secrets.token_hex(4)}"
    try:
        (write_tar if args.format == "tar.gz" else write_zip)(partial, rows, mtime)
        target = output / archive_name
        os.replace(partial, target)
    finally:
        partial.unlink(missing_ok=True)
    sha = digest_file(target)
    (output / f"{archive_name}.sha256").write_text(f"{sha}  {archive_name}\n")
    record = {**metadata, "archive": {"name": archive_name, "sha256": sha, "size": target.stat().st_size}}
    (output / f"{stem}.json").write_text(json.dumps(record, indent=2, sort_keys=True) + "\n")
    print(json.dumps({"archive": str(target), "sha256": sha, "size": target.stat().st_size,
                      "files": len(digests) + 1, "symlinks": len(listing["symlinks"]),
                      "build_paths_in_binaries": binary_leaks}, indent=2))
    return 0


def safe_member(name: str, stem: str) -> str:
    """The path below the top directory; refuses names that leave it."""
    path = PurePosixPath(name)
    if "\\" in name or path.is_absolute() or ".." in path.parts or not path.parts or path.parts[0] != stem:
        raise BuildError(f"unsafe or unexpected archive member {name!r}")
    return PurePosixPath(*path.parts[1:]).as_posix() if len(path.parts) > 1 else ""


def extract(archive: Path, stem: str, destination: Path) -> None:
    """Unpacks regular files, directories and, from tar, symbolic links that stay inside
    the package. Modes are 0755 or 0644; owners and times are not restored."""
    root = destination / stem
    root.mkdir(parents=True)
    links = []
    if archive.name.endswith(".zip"):
        with zipfile.ZipFile(archive) as data:
            for info in data.infolist():
                relative = safe_member(info.filename.rstrip("/"), stem)
                mode = info.external_attr >> 16
                if stat.S_ISLNK(mode):
                    raise BuildError(f"symbolic link in a ZIP package: {info.filename}")
                target = root / relative
                if info.is_dir():
                    target.mkdir(parents=True, exist_ok=True)
                    continue
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(data.read(info))
                target.chmod(0o755 if mode & 0o111 else 0o644)
        return
    with tarfile.open(archive, "r:gz") as data:
        for member in data.getmembers():
            relative = safe_member(member.name, stem)
            target = root / relative
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                with data.extractfile(member) as source, target.open("wb") as sink:
                    shutil.copyfileobj(source, sink)
                target.chmod(0o755 if member.mode & 0o111 else 0o644)
            elif member.issym():
                link = PurePosixPath(member.linkname)
                resolved = PurePosixPath(posixpath.normpath((PurePosixPath(relative).parent / link).as_posix()))
                if link.is_absolute() or resolved.parts[:1] == ("..",) or str(resolved) == ".":
                    raise BuildError(f"symbolic link {member.name} points outside the package: {member.linkname}")
                links.append((target, member.linkname))
            else:
                raise BuildError(f"unexpected archive member type: {member.name}")
    for target, linkname in links:
        target.parent.mkdir(parents=True, exist_ok=True)
        os.symlink(linkname, target)


def clean_environment(forbidden: list[Path]) -> dict[str, str]:
    """This environment without what points CMake, the loader or Python elsewhere, and
    without PATH entries in the given directories."""
    env = {}
    for name, value in os.environ.items():
        upper = name.upper()
        if upper in SEARCH_VARIABLES or upper.startswith(SEARCH_PREFIXES):
            continue
        env[name] = value
    for name in [n for n in env if n.upper() == "PATH"]:
        entries = [entry for entry in env[name].split(os.pathsep)
                   if entry and not any(build_sdk.contains(root, Path(entry).resolve()) for root in forbidden)]
        env[name] = os.pathsep.join(entries)
    return env


def run_json(command: list[str], env: dict, label: str) -> dict:
    call = subprocess.run(command, env=env, capture_output=True, text=True, timeout=600)
    if call.returncode != 0:
        raise BuildError(f"{label} failed with exit {call.returncode}: {call.stderr.strip()}")
    lines = [line for line in call.stdout.splitlines() if line.strip()]
    try:
        return json.loads(lines[-1])
    except (IndexError, ValueError) as error:
        raise BuildError(f"{label} printed no JSON: {call.stdout!r}") from error


PYTHON_CHECK = """
import json, sys
from pathlib import Path
root = Path(sys.argv[1])
sys.path.insert(0, str(root / "share/OpenObjectAudio/python"))
import ooa
library = ooa.Library.from_prefix(root)
report = library.capability_report()
report["module"] = ooa.__file__
print(json.dumps(report))
"""


def verify(args) -> int:
    archive = args.archive.resolve()
    work = args.work.resolve()
    if work.exists() and any(work.iterdir()):
        raise BuildError(f"--work {work} must be a new or empty directory")
    stem = next((archive.name[:-len(suffix)] for suffix in FORMATS.values() if archive.name.endswith(suffix)), None)
    if not stem:
        raise BuildError(f"{archive.name} is not a .tar.gz or .zip package")
    sidecar = archive.with_name(archive.name + ".sha256")
    try:
        expected, named = sidecar.read_text().split()
    except (OSError, ValueError) as error:
        raise BuildError(f"cannot read {sidecar.name}: {error}") from error
    actual = digest_file(archive)
    if named != archive.name or expected != actual:
        raise BuildError(f"{archive.name} has SHA-256 {actual}; {sidecar.name} records {expected} for {named}")
    result = {"tool": "sdk_package", "archive": archive.name, "sha256": actual}

    # A new directory whose path has a space: nothing of the build is at this location.
    extracted = work / "unpacked package"
    work.mkdir(parents=True, exist_ok=True)
    extract(archive, stem, extracted)
    root = extracted / stem
    metadata = json.loads((root / METADATA).read_text())
    if metadata.get("name") != stem:
        raise BuildError(f"{METADATA} names {metadata.get('name')!r}, the archive {stem!r}")

    listed = {}
    for line in (root / CHECKSUMS).read_text().splitlines():
        digest, _, path = line.partition("  ")
        listed[path] = digest
    present = build_sdk.tree_listing(root)
    unlisted = sorted(set(present["files"]) - set(listed) - {CHECKSUMS})
    absent = sorted(set(listed) - set(present["files"]))
    changed = sorted(path for path, digest in listed.items() if present["files"].get(path, digest) != digest)
    if unlisted or absent or changed:
        raise BuildError(f"package contents differ from {CHECKSUMS}: unlisted {unlisted[:5]}, missing {absent[:5]}, "
                         f"changed {changed[:5]}")
    if present["symlinks"] != metadata["symlinks"]:
        raise BuildError(f"symbolic links {present['symlinks']} differ from {METADATA}: {metadata['symlinks']}")
    if header_abi(root / "include/ooa/ooa.h") != metadata["abi"]:
        raise BuildError(f"include/ooa/ooa.h does not declare ABI {metadata['abi']}")
    result["files"] = len(present["files"])

    forbidden = [Path(path).resolve() for path in args.forbid]
    text_leaks, binary_leaks = scan({path: root / path for path in present["files"]},
                                    forbidden_roots({"forbidden": [str(path) for path in forbidden]}))
    if text_leaks:
        raise BuildError("package files name build-machine directories: "
                         + ", ".join(leak["file"] for leak in text_leaks[:20]))
    result["build_paths_in_binaries"] = binary_leaks

    # Build the installed examples against the unpacked prefix alone.
    env = clean_environment(forbidden)
    examples = work / "examples build"
    configure = ["cmake", "-S", str(root / EXAMPLES), "-B", str(examples), "-DCMAKE_BUILD_TYPE=Release",
                 f"-DCMAKE_PREFIX_PATH={root}", "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF",
                 "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF"]
    for command in (configure, ["cmake", "--build", str(examples), "--config", "Release"]):
        call = subprocess.run(command, env=env, capture_output=True, text=True)
        if call.returncode != 0:
            raise BuildError(f"{' '.join(command)} failed:\n{call.stdout[-4000:]}{call.stderr[-4000:]}")
    found = build_sdk.cmake_cache(examples).get("OpenObjectAudio_DIR")
    if not found or not build_sdk.contains(root.resolve(), Path(found).resolve()):
        raise BuildError(f"the examples found OpenObjectAudio at {found!r}, not in the unpacked package")
    program = build_sdk.built_program(examples, "ooa_c_capabilities", "Release")
    if program is None:
        raise BuildError("the examples build produced no ooa_c_capabilities")
    c_report = run_json([str(program)], env, "ooa_c_capabilities")
    abi = [metadata["abi"]["major"], metadata["abi"]["minor"]]
    available = sorted(name for name, on in c_report["features"].items() if on)
    problems = []
    if c_report["header_abi"] != abi or c_report["library_abi"] != abi:
        problems.append(f"ABI {c_report['header_abi']} in the header, {c_report['library_abi']} in the library, "
                        f"{abi} in {METADATA}")
    if c_report["library_version"] != metadata["version"]:
        problems.append(f"library version {c_report['library_version']}, package {metadata['version']}")
    if available != sorted(metadata["features"]):
        problems.append(f"library modules {available}, package {sorted(metadata['features'])}")
    result["c_example"] = c_report

    python_report = run_json([sys.executable, "-I", "-c", PYTHON_CHECK, str(root)], env, "Python wrapper")
    if not build_sdk.contains(root.resolve(), Path(python_report.pop("module")).resolve()):
        problems.append("Python imported ooa from outside the package")
    if [python_report["abi_major"], python_report["abi_minor"]] != abi \
            or python_report["library_version"] != metadata["version"] \
            or python_report["features"] != c_report["features"]:
        problems.append(f"Python reports ABI {python_report['abi_major']}.{python_report['abi_minor']}, version "
                        f"{python_report['library_version']} and {python_report['features']}")
    result["python"] = python_report

    cli = root / "bin" / ("ooa.exe" if os.name == "nt" else "ooa")
    if cli.is_file():
        cli_report = run_json([str(cli), "capabilities"], env, "ooa capabilities")
        if cli_report["features"] != c_report["features"] or [cli_report["abi_major"], cli_report["abi_minor"]] != abi \
                or cli_report["library_version"] != metadata["version"]:
            problems.append(f"ooa capabilities reports {cli_report['features']}")
        result["cli"] = {key: cli_report[key] for key in ("abi_major", "abi_minor", "library_version", "features")}
    if problems:
        raise BuildError("; ".join(problems))
    result["status"] = "ok"
    (work / "ooa-package-verify.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))
    return 0


def add_commands(commands) -> None:
    pack = commands.add_parser("package", help="pack a built, tested and published release SDK into one archive")
    pack.add_argument("--config", choices=tuple(build_sdk.CONFIG_FEATURES), required=True)
    pack.add_argument("--build", type=Path, required=True, help="the --build directory of the build")
    pack.add_argument("--install", type=Path, required=True, help="the --install directory of the build")
    pack.add_argument("--output", type=Path, required=True, help="directory for the archive and its records")
    pack.add_argument("--format", choices=tuple(FORMATS), default="zip" if os.name == "nt" else "tar.gz")
    pack.add_argument("--allow-dirty", action="store_true",
                      help="package an SDK built from uncommitted changes; the name and records say so")
    check = commands.add_parser("verify-package", help="unpack a package into a new directory and consume it there")
    check.add_argument("archive", type=Path)
    check.add_argument("--work", type=Path, required=True, help="new or empty directory to unpack and build in")
    check.add_argument("--forbid", type=Path, action="append", default=[],
                       help="directory of the build machine (source, cache, build, install) the package must not "
                            "name; its PATH entries are dropped (repeatable)")


def main(args) -> int:
    try:
        return package(args) if args.command == "package" else verify(args)
    except BuildError as error:
        print(f"[sdk_package] error: {error}", file=sys.stderr)
        return 1

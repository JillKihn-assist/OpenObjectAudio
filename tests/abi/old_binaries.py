#!/usr/bin/env python3
"""Run binaries built against the ABI 1.4 release on a newer libooa.

The frozen ABI 1.4 hosts (tests/abi/1.4/clients) are compiled and linked
against the default core SDK built from the commit that shipped ABI 1.4. That
SDK is then deleted, so the executables can load libooa only from the SDK under
test, and CTest runs them there. Before the run, each host's libooa must
resolve to the library under test.

Linux only: the loader is asked with ldd, and LD_LIBRARY_PATH takes the place
of the deleted SDK.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from build_libear import cmake_cache

CLIENTS = ROOT / "tests" / "abi" / "1.4" / "clients"
FROZEN_HEADER = ROOT / "tests" / "abi" / "1.4" / "ooa" / "ooa.h"
# OpenObjectAudio main when ABI 1.4 shipped; tests/abi/1.4/ooa/ooa.h is its header.
ABI_1_4_COMMIT = "e8e099fc1ec2f41954a8ba3aa0047194edfc6534"


def run(command, **kwargs):
    print("+", " ".join(str(part) for part in command), flush=True)
    return subprocess.run([str(part) for part in command], check=True, **kwargs)


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def extract_commit(commit: str, destination: Path) -> None:
    present = subprocess.run(["git", "-C", str(ROOT), "cat-file", "-e", f"{commit}^{{commit}}"],
                             capture_output=True).returncode == 0
    if not present:
        run(["git", "-C", ROOT, "fetch", "--no-tags", "--depth", "1", "origin", commit])
    archive = subprocess.run(["git", "-C", str(ROOT), "archive", "--format=tar", commit],
                             check=True, capture_output=True).stdout
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        if hasattr(tarfile, "data_filter"):
            tar.extractall(destination, filter="data")
        else:
            tar.extractall(destination)


def package_libdir(prefix: Path) -> Path:
    configs = [p for p in prefix.rglob("OpenObjectAudioConfig.cmake") if p.is_file()]
    if len(configs) != 1:
        sys.exit(f"expected one OpenObjectAudioConfig.cmake under {prefix}, found {len(configs)}")
    # OOA packages install their config in <libdir>/cmake/OpenObjectAudio.
    return configs[0].parent.parent.parent


def linked_libooa(program: Path, environment: dict) -> tuple[str, str] | None:
    """The libooa soname a program needs and the file the loader resolves it to."""
    listing = subprocess.run(["ldd", str(program)], check=True, capture_output=True, text=True,
                             env=environment).stdout
    for line in listing.splitlines():
        name, _, target = line.strip().partition(" => ")
        if name.startswith("libooa.so"):
            return name, target.rsplit(" (0x", 1)[0].strip()
    return None


def verify_link(program: Path, env: dict, libdir: Path) -> tuple[str, str]:
    link = linked_libooa(program, env)
    if not link:
        sys.exit(f"{program.name}: missing shared libooa dependency")
    soname, resolved = link
    library = Path(resolved).resolve()
    if not library.is_file() or library.parent != libdir.resolve():
        sys.exit(f"{program.name}: {soname} resolves to {resolved!r}, expected a library in {libdir}")
    return soname, str(library)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--sdk", type=Path, required=True, help="installed SDK whose libooa runs the old binaries")
    parser.add_argument("--features", required=True,
                        help="capabilities of that libooa, comma-separated (build_sdk names), or none")
    parser.add_argument("--work", type=Path, required=True, help="new, empty working directory")
    parser.add_argument("--commit", default=ABI_1_4_COMMIT, help="commit that shipped ABI 1.4")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    args = parser.parse_args()
    if not sys.platform.startswith("linux"):
        parser.error("old binary runs are checked on Linux")
    work = args.work.resolve()
    if work.exists() and any(work.iterdir()):
        parser.error(f"{work} is not empty")
    sdk = args.sdk.resolve()
    libdir = package_libdir(sdk)
    features = args.features.replace(",", ";")
    source, old_build, old_sdk, clients = (work / name for name in ("source", "old-build", "old-sdk", "clients"))
    source.mkdir(parents=True)

    # The ABI 1.4 SDK in its default core configuration: it only provides the
    # library the hosts link against, which every configuration exports alike.
    extract_commit(args.commit, source)
    run(["cmake", "-S", source, "-B", old_build, "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=OFF"])
    run(["cmake", "--build", old_build, "--config", "Release", "--parallel", args.jobs])
    run(["cmake", "--install", old_build, "--config", "Release", "--prefix", old_sdk])
    shipped = old_sdk / "include" / "ooa" / "ooa.h"
    if digest(shipped) != digest(FROZEN_HEADER):
        sys.exit(f"{args.commit} does not install the frozen ABI 1.4 header")

    linked_against = package_libdir(old_sdk)
    package = linked_against / "cmake" / "OpenObjectAudio"
    run(["cmake", "-S", CLIENTS, "-B", clients, "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_PREFIX_PATH={old_sdk}",
         "-DOOA_TEST_SDK_VERSION=0.2.0", f"-DOpenObjectAudio_DIR:PATH={package}", f"-DOOA_EXPECTED_FEATURES={features}"])
    resolved = cmake_cache(clients).get("OpenObjectAudio_DIR")
    if not resolved or Path(resolved).resolve() != package.resolve():
        sys.exit(f"OpenObjectAudio_DIR resolved to {resolved!r}, expected {package}")
    run(["cmake", "--build", clients, "--config", "Release", "--parallel", args.jobs])
    programs = [Path(p) for p in (clients / "hosts-Release.txt").read_text().splitlines()]
    if not programs:
        sys.exit("no ABI 1.4 hosts built")
    # Verify the build RPATH without an inherited SDK override, before
    # removing the release used at link time.
    clean = os.environ.copy()
    clean.pop("LD_LIBRARY_PATH", None)
    original = {p: verify_link(p, clean, linked_against) for p in programs}
    shutil.rmtree(old_sdk)
    shutil.rmtree(old_build)

    environment = os.environ.copy()
    inherited = environment.get("LD_LIBRARY_PATH")
    environment["LD_LIBRARY_PATH"] = str(libdir) + (os.pathsep + inherited if inherited else "")
    hosts = {}
    for program in programs:
        soname, resolved = verify_link(program, environment, libdir)
        old_soname, old_path = original[program]
        if soname != old_soname:
            sys.exit(f"{program.name}: dependency changed from {old_soname} to {soname}")
        hosts[program.name] = {"needs": soname, "original": old_path, "loads": resolved}
    print(json.dumps({"abi_1_4_commit": args.commit, "linked_against": str(linked_against),
                      "frozen_header_sha256": digest(FROZEN_HEADER), "hosts": hosts}, indent=2), flush=True)
    run(["ctest", "--test-dir", clients, "-C", "Release", "--output-on-failure"], env=environment)
    return 0


if __name__ == "__main__":
    sys.exit(main())

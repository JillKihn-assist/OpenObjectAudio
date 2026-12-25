# SPDX-License-Identifier: Apache-2.0
"""Build one C11 host per installed SDK and run each binary with both libraries."""

import argparse
import os
from pathlib import Path
import subprocess
import sys


HERE = Path(__file__).resolve().parent


def build(sdk: Path, build_dir: Path, version: str):
    target = f"ooa_installed_abi_{version}_host"
    configs = list(sdk.rglob("OpenObjectAudioConfig.cmake"))
    if len(configs) != 1:
        sys.exit(f"expected one OpenObjectAudioConfig.cmake under {sdk}")
    sdk_version = ["-DOOA_TEST_SDK_VERSION=0.2.0"] if version == "1_5" else []
    subprocess.run(["cmake", "-S", HERE.parents[1] / "installed", "-B", build_dir, *sdk_version,
                    "-DCMAKE_BUILD_TYPE=Release", f"-DOpenObjectAudio_DIR:PATH={configs[0].parent}"], check=True)
    subprocess.run(["cmake", "--build", build_dir, "--config", "Release", "--target", target], check=True)
    paths = (build_dir / f"{target}-Release.txt").read_text(encoding="utf-8").splitlines()
    program, library = [Path(p).resolve(strict=True) for p in paths]
    if not library.is_relative_to(sdk):
        sys.exit(f"{target} links {library} outside {sdk}")
    return program, library


def run(program: Path, library: Path, version: str):
    env = os.environ.copy()
    if sys.platform == "win32":
        env["PATH"] = str(library.parent) + os.pathsep + env["PATH"]
    else:
        key = "DYLD_LIBRARY_PATH" if sys.platform == "darwin" else "LD_LIBRARY_PATH"
        env[key] = str(library.parent)
    result = subprocess.run([program, version], env=env, stdout=subprocess.PIPE, encoding="utf-8", check=True)
    loaded = Path(result.stdout.rstrip("\r\n"))
    if not loaded.samefile(library):
        sys.exit(f"{program.name} loaded {loaded} instead of {library}")
    print(f"{program.name} -> {version} ({loaded})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--old-sdk", required=True, type=Path, help="installed SDK from 3eaf467")
    parser.add_argument("--sdk", required=True, type=Path, help="installed SDK under test")
    parser.add_argument("--work", required=True, type=Path, help="new or empty build directory")
    args = parser.parse_args()
    work = args.work.resolve()
    if work.exists() and any(work.iterdir()):
        parser.error(f"{work} must be empty")
    old = args.old_sdk.resolve()
    if (old / "include/ooa/ooa.h").read_text(encoding="utf-8") != (HERE / "ooa/ooa.h").read_text(encoding="utf-8"):
        parser.error("the old SDK header differs from the 1.5 snapshot at 3eaf467")
    before, old_library = build(old, work / "old", "1_5")
    after, new_library = build(args.sdk.resolve(), work / "new", "current")
    for program in (before, after):
        run(program, old_library, "1.5")
        run(program, new_library, "current")


if __name__ == "__main__":
    main()

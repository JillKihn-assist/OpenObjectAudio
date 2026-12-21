#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild a macOS FFmpeg backend from its source kit in an empty directory."""

import argparse
import filecmp
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile


def check(prefix: Path, archive: Path, work: Path):
    package = Path(__file__).resolve().parents[1] / "tools" / "package_ffmpeg_source.py"
    cmd = [sys.executable, "-B", package, "--archive", archive, "--prefix"]
    first, second = work / "first.tar", work / "second.tar"
    for output in (first, second):
        subprocess.run([*cmd, prefix, "--output", output], check=True)
    if not filecmp.cmp(first, second, shallow=False):
        raise ValueError("repeated source kits differ")

    # Change a copied patch while retaining the receipt and the built libraries.
    changed = work / "changed"
    shutil.copytree(prefix / "ooa-inputs", changed / "ooa-inputs")
    (changed / "lib").symlink_to(prefix / "lib", target_is_directory=True)
    for name in ("COPYING.LGPLv2.1", "ooa-backend.json"):
        shutil.copyfile(prefix / name, changed / name)
    (changed / "ooa-inputs/macos-exports.patch").write_bytes(b"")
    rejected = work / "rejected.tar"
    result = subprocess.run([*cmd, changed, "--output", rejected], capture_output=True)
    if not result.returncode or rejected.exists():
        raise ValueError("modified input was packaged")

    tree = work / "source kit"
    with tarfile.open(first) as bundle:
        bundle.extractall(tree, filter="data")
    source = json.loads((prefix / "ooa-backend.json").read_bytes())
    if source != json.loads((tree / "ooa-backend.json").read_bytes()):
        raise ValueError("incorrect build receipt in source kit")
    options = ["--with-file-io"] if source["file_io"] else []
    subprocess.run([sys.executable, "-B", "tools/build_ffmpeg_backend.py", "--macos-shared", *options,
                    "--archive", source["release"] + ".tar.xz", "--output", "rebuilt"], cwd=tree, check=True)
    rebuilt = json.loads((tree / "rebuilt/ooa-backend.json").read_bytes())
    # Linked bytes may change with the SDK or toolchain. Compare ABI names,
    # configure options and every source input in both directions.
    for receipt in (source, rebuilt):
        for name in receipt["install_names"]:
            del receipt["sha256"][name]
    for field in ("archive_sha256", "configure", "FFMPEG_LICENSE", "install_names", "sha256"):
        if source[field] != rebuilt[field]:
            raise ValueError(f"rebuilt backend differs: {field}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--prefix", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        check(args.prefix.resolve(), args.archive.resolve(), Path(temp))

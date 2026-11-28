#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Install Boost.Program_options and Boost.JSON for the file CLI from a pinned local archive."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--sanitizers", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    pin = json.loads((root / "third_party/libear/pinned.json").read_text())["dependencies"]["boost"]
    output = args.output.resolve()
    if args.jobs < 1 or (output.exists() and any(output.iterdir())):
        parser.error("supply positive --jobs and an empty output directory")
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as work, args.archive.open("rb") as data:
        if hashlib.file_digest(data, "sha256").hexdigest() != pin["archive_sha256"]:
            parser.error("Boost archive SHA-256 differs from the project pin")
        data.seek(0)
        with tarfile.open(fileobj=data, mode="r:xz") as archive:
            archive.extractall(work, filter="data")
        source = Path(work) / pin["archive_root"]
        subprocess.run(["./bootstrap.sh", "--with-libraries=program_options,json"], cwd=source, check=True)
        command = ["./b2", "--with-program_options", "--with-json", "link=static", "variant=release",
                   "cxxstd=20", "--layout=system", f"--prefix={output}", f"-j{args.jobs}", "install"]
        if args.sanitizers:
            command.extend(["cxxflags=-fsanitize=address,undefined -fno-omit-frame-pointer",
                            "linkflags=-fsanitize=address,undefined"])
        subprocess.run(command, cwd=source, check=True)
        shutil.copyfile(source / "LICENSE_1_0.txt", output / "LICENSE_1_0.txt")
        hashes = {}
        for name in ("program_options", "json", "container"):
            path = output / "lib" / f"libboost_{name}.a"
            if path.is_file():
                hashes[path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
        (output / "ooa-cli-boost.json").write_text(json.dumps(
            {**pin, "command": command, "sha256": hashes}, indent=2) + "\n")


if __name__ == "__main__":
    main()

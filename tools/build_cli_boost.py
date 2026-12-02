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
    # On Windows the libraries are built with MSVC, the compiler of the SDK build.
    windows = os.name == "nt"
    if windows and args.sanitizers:
        parser.error("sanitized CLI Boost is built with GCC or Clang")
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as work, args.archive.open("rb") as data:
        if hashlib.file_digest(data, "sha256").hexdigest() != pin["archive_sha256"]:
            parser.error("Boost archive SHA-256 differs from the project pin")
        data.seek(0)
        with tarfile.open(fileobj=data, mode="r:xz") as archive:
            archive.extractall(work, filter="data")
        source = Path(work) / pin["archive_root"]
        env = dict(os.environ)
        if windows:
            # Boost's batch files call their siblings from the working directory.
            for name in [key for key in env if key.upper() == "NODEFAULTCURRENTDIRECTORYINEXEPATH"]:
                del env[name]
            subprocess.run(["cmd", "/c", str(source / "bootstrap.bat")], cwd=source, env=env, check=True)
            platform = ["toolset=msvc", "address-model=64", "threading=multi", "runtime-link=shared"]
        else:
            subprocess.run(["./bootstrap.sh", "--with-libraries=program_options,json"], cwd=source, check=True)
            platform = []
        command = ["./b2", "--with-program_options", "--with-json", "link=static", "variant=release", *platform,
                   "cxxstd=20", "--layout=system", f"--prefix={output}", f"-j{args.jobs}", "install"]
        if args.sanitizers:
            command.extend(["cxxflags=-fsanitize=address,undefined -fno-omit-frame-pointer",
                            "linkflags=-fsanitize=address,undefined"])
        # A relative program name would be searched for outside the working directory on Windows.
        subprocess.run([str(source / ("b2.exe" if windows else "b2")), *command[1:]], cwd=source, env=env, check=True)
        shutil.copyfile(source / "LICENSE_1_0.txt", output / "LICENSE_1_0.txt")
        hashes = {}
        for name in ("program_options", "json", "container"):
            path = output / "lib" / f"libboost_{name}{'.lib' if windows else '.a'}"
            if path.is_file():
                hashes[path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
        (output / "ooa-cli-boost.json").write_text(json.dumps(
            {**pin, "command": command, "sha256": hashes}, indent=2) + "\n")


if __name__ == "__main__":
    main()

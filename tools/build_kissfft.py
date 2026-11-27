#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build and install the pinned double-precision KISS FFT from a local archive."""

import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("prefix", type=Path, help="installation directory")
    args = parser.parse_args()
    manifest = Path(__file__).resolve().parents[1] / "third_party/kissfft/pinned.json"
    pin = json.loads(manifest.read_text())
    data = args.archive.read_bytes()
    if hashlib.sha256(data).hexdigest() != pin["archive_sha256"]:
        parser.error("KISS FFT archive SHA-256 differs from pinned.json")

    prefix = args.prefix.resolve()
    with tempfile.TemporaryDirectory(prefix="ooa-kissfft-") as temp:
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
            archive.extractall(temp, filter="data")
        source = Path(temp) / ("kissfft-" + pin["version"])
        build = Path(temp) / "build"
        configure = [
            "cmake", "-S", str(source), "-B", str(build), "-DCMAKE_BUILD_TYPE=Release",
            f"-DCMAKE_INSTALL_PREFIX={prefix}", "-DCMAKE_INSTALL_INCLUDEDIR=include",
            "-DCMAKE_INSTALL_LIBDIR=lib", "-DCMAKE_INSTALL_BINDIR=bin",
            "-DCMAKE_POSITION_INDEPENDENT_CODE=ON", "-DKISSFFT_DATATYPE=double",
            "-DKISSFFT_STATIC=ON", "-DKISSFFT_TEST=OFF", "-DKISSFFT_TOOLS=OFF",
            "-DKISSFFT_PKGCONFIG=OFF", "-DKISSFFT_OPENMP=OFF",
        ]
        subprocess.run(configure, check=True)
        subprocess.run(["cmake", "--build", build, "--config", "Release"], check=True)
        receipt = prefix / "ooa-kissfft.json"
        receipt.unlink(missing_ok=True)
        subprocess.run(["cmake", "--install", build, "--config", "Release"], check=True)
        installed = [Path(line) for line in (build / "install_manifest.txt").read_text().splitlines()]
        license_dir = prefix / "share/licenses/kissfft"
        license_dir.mkdir(parents=True, exist_ok=True)
        for name in ("COPYING", "LICENSES/BSD-3-Clause"):
            installed.append(shutil.copyfile(source / name, license_dir / Path(name).name))
        report = {
            **pin,
            "configure": configure,
            "environment": {key: os.environ.get(key) for key in ("CFLAGS", "CXXFLAGS", "LDFLAGS")},
            "sha256": {p.relative_to(prefix).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
                       for p in sorted(installed)},
        }
        receipt.write_text(json.dumps(report, indent=2) + "\n")
        print(receipt)


if __name__ == "__main__":
    main()

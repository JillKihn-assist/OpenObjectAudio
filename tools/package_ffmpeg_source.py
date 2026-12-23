#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Package the source inputs recorded by an OpenObjectAudio macOS FFmpeg build."""

import argparse
import hashlib
import io
import json
from pathlib import Path
import tarfile

import build_ffmpeg_backend as recipe


def write_kit(prefix: Path, archive: Path, output: Path):
    root = Path(__file__).resolve().parents[1]
    receipt = (prefix / "ooa-backend.json").read_bytes()
    manifest = json.loads(receipt)
    if (manifest["release"] != recipe.RELEASE or manifest["archive_sha256"] != recipe.ARCHIVE_SHA256
            or manifest.get("linkage") != "macos-shared"
            or manifest["FFMPEG_LICENSE"] != "LGPL version 2.1 or later"):
        raise ValueError("expected the pinned macOS shared LGPL FFmpeg build")

    file_io = manifest["file_io"]
    patches = ["eac3-observer.patch", "ooa_eac3.h", "macos-exports.patch"]
    libraries = ["libavcodec.dylib", "libavutil.dylib"]
    if file_io:
        patches.append("matroska-padding.patch")
        libraries.append("libavformat.dylib")

    # A different checkout may have changed the recipe since the libraries
    # were built. Check the exact script and inputs placed in the tarball.
    hashes = manifest["sha256"]
    if set(hashes) != {*libraries, *patches, "COPYING.LGPLv2.1", "build_ffmpeg_backend.py"}:
        raise ValueError("unexpected inputs in the backend receipt")
    for name in libraries:
        if recipe.digest(prefix / "lib" / name) != hashes[name]:
            raise ValueError(f"installed library differs from the build receipt: {name}")
    source = archive.read_bytes()
    if hashlib.sha256(source).hexdigest() != recipe.ARCHIVE_SHA256:
        raise ValueError("expected the pinned FFmpeg source archive")

    files = {
        f"{recipe.RELEASE}.tar.xz": source,
        "LICENSE": (root / "LICENSE").read_bytes(),
        "ooa-backend.json": receipt,
    }
    inputs = {"tools/build_ffmpeg_backend.py": Path(recipe.__file__),
              "COPYING.LGPLv2.1": prefix / "COPYING.LGPLv2.1"}
    for name in patches:
        inputs["third_party/ffmpeg/" + name] = prefix / "ooa-inputs" / name
    for member, path in inputs.items():
        data = path.read_bytes()
        if hashlib.sha256(data).hexdigest() != hashes[path.name]:
            raise ValueError(f"source input differs from the build receipt: {path.name}")
        files[member] = data

    command = ("python3 tools/build_ffmpeg_backend.py --macos-shared"
               + (" --with-file-io" if file_io else "")
               + f" --archive {recipe.RELEASE}.tar.xz --output rebuilt")
    files["BUILD.txt"] = f"""{recipe.RELEASE} with OpenObjectAudio modifications

FFmpeg is copyright the FFmpeg developers and individual contributors.
See COPYING.LGPLv2.1 and the notices in the original source archive.
LICENSE covers the OpenObjectAudio build tool.

Build on macOS with Python 3.12+, a C compiler, make and patch.
Set MACOSX_DEPLOYMENT_TARGET to the host's deployment target before building.
Run this command from the directory containing BUILD.txt.

{command}

ooa-backend.json records the source, configuration and checksums.
The modifications in third_party/ffmpeg add an E-AC-3 observer, export
observer symbols and AAC tables for MPEG-H. File-I/O builds also offer
per-input Matroska padding export and strict demux error reporting.
To test a compatible replacement, edit the patches before rebuilding.
The loader uses the dylib names under install_names.
""".encode()

    with tarfile.open(output, "x") as bundle:
        for name, data in sorted(files.items()):
            item = tarfile.TarInfo(name)
            item.size = len(data)
            bundle.addfile(item, io.BytesIO(data))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--prefix", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        write_kit(args.prefix, args.archive, args.output)
    except (OSError, ValueError, KeyError) as error:
        parser.error(str(error))

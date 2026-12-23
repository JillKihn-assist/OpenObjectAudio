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
            or manifest.get("source_patches") != [] or manifest["opus_reference"]
            or manifest.get("linkage") != "macos-shared"
            or manifest["FFMPEG_LICENSE"] != "LGPL version 2.1 or later"):
        raise ValueError("expected the pinned unmodified macOS shared LGPL FFmpeg build")

    file_io = manifest["file_io"]
    libraries = ["libavcodec.dylib", "libavutil.dylib"]
    if file_io:
        libraries.append("libavformat.dylib")

    # The source kit regenerates the MPEG-H data from the same archive.
    # Verify the installed outputs and the exact recipe in this checkout.
    inputs = {name: root / name for name in ("tools/build_ffmpeg_backend.py", "tools/extract_mpegh_aac.py",
                                             "third_party/ffmpeg/mpegh-aac-pinned.json")}
    inputs["COPYING.LGPLv2.1"] = prefix / "COPYING.LGPLv2.1"
    outputs = [prefix / "lib" / name for name in libraries]
    outputs.extend([prefix / "share/ooa/ooa_mpegh_aac.hpp", prefix / "share/ooa/ooa-mpegh-aac.json"])
    hashes = manifest["sha256"]
    if set(hashes) != {path.name for path in [*inputs.values(), *outputs]}:
        raise ValueError("unexpected inputs in the backend receipt")
    for path in outputs:
        if recipe.digest(path) != hashes[path.name]:
            raise ValueError(f"installed output differs from the build receipt: {path.name}")
    source = archive.read_bytes()
    if hashlib.sha256(source).hexdigest() != recipe.ARCHIVE_SHA256:
        raise ValueError("expected the pinned FFmpeg source archive")

    files = {
        f"{recipe.RELEASE}.tar.xz": source,
        "LICENSE": (root / "LICENSE").read_bytes(),
        "ooa-backend.json": receipt,
    }
    for member, path in inputs.items():
        data = path.read_bytes()
        if hashlib.sha256(data).hexdigest() != hashes[path.name]:
            raise ValueError(f"source input differs from the build receipt: {path.name}")
        files[member] = data

    command = ("python3 tools/build_ffmpeg_backend.py --macos-shared"
               + (" --with-file-io" if file_io else "")
               + f" --archive {recipe.RELEASE}.tar.xz --output rebuilt")
    files["BUILD.txt"] = f"""Unmodified {recipe.RELEASE} for OpenObjectAudio

FFmpeg is copyright the FFmpeg developers and individual contributors.
See COPYING.LGPLv2.1 and the notices in the original source archive.
LICENSE covers the OpenObjectAudio build and extraction tools.

Build on macOS with Python 3.12+, a C compiler and make.
Set MACOSX_DEPLOYMENT_TARGET to the host's deployment target before building.
Run this command from the directory containing BUILD.txt.

{command}

ooa-backend.json records the source, configuration and checksums.
The recipe builds FFmpeg as supplied and extracts AAC tables for MPEG-H
from libavcodec/aactab.c into rebuilt/share/ooa. The tables keep their
upstream notices and license. third_party/ffmpeg/mpegh-aac-pinned.json
identifies the inputs and expected output.

For a modified FFmpeg build, unpack the archive, edit the source and run
the recorded configure command in a build directory with the source in
./src. Run make install-libs install-headers. The loader uses the dylib
names under install_names. Preserve the public FFmpeg ABI.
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

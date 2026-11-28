#!/usr/bin/env python3
"""Build the pinned scalar E-AC-3 backend from a local release archive."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tarfile


RELEASE = "ffmpeg-9.0.2"
ARCHIVE_SHA256 = "8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e"
OPTIONS = [
    "--disable-everything", "--disable-autodetect", "--disable-programs",
    "--disable-doc", "--disable-network", "--disable-avdevice",
    "--disable-avfilter", "--disable-swresample", "--disable-swscale", "--disable-asm",
    "--enable-decoder=eac3", "--enable-parser=ac3",
]
FILE_IO_OPTIONS = [
    "--enable-avformat", "--enable-protocol=file",
    "--enable-demuxer=ac3,eac3,mov,matroska,wav", "--enable-muxer=wav",
    "--enable-encoder=pcm_f32le",
]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True,
                        help="empty or new directory for include/, lib/, source and build evidence")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--with-file-io", action="store_true",
                        help="include local media demuxing and float WAVE export")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if digest(args.archive) != ARCHIVE_SHA256:
        parser.error(f"expected {RELEASE} archive SHA-256 {ARCHIVE_SHA256}")
    output = args.output.resolve()
    if output.exists() and any(output.iterdir()):
        parser.error(f"output directory must be empty: {output}")
    output.mkdir(parents=True, exist_ok=True)
    build = output / "build"
    build.mkdir()
    with tarfile.open(args.archive, "r:xz") as archive:
        # The exact release archive was authenticated above.
        archive.extractall(output, filter="data")
    source = output / RELEASE
    inputs = Path(__file__).resolve().parents[1] / "third_party" / "ffmpeg"
    # Keep the exact modifications alongside their corresponding source.
    materials = output / "ooa-inputs"
    materials.mkdir()
    patch_names = ["eac3-observer.patch"]
    if args.with_file_io:
        patch_names.append("matroska-padding.patch")
    patches = [Path(shutil.copy(inputs / name, materials)) for name in patch_names]
    header = Path(shutil.copy(inputs / "ooa_eac3.h", materials))
    for patch in patches:
        with patch.open("rb") as data:
            subprocess.run(["patch", "-p1"], cwd=source, stdin=data, check=True)
    shutil.copy(header, source / "libavcodec")
    profile_options = FILE_IO_OPTIONS if args.with_file_io else ["--disable-avformat"]
    configure = [str(source / "configure"), f"--prefix={output}", *OPTIONS, *profile_options]
    with (output / "configure.log").open("w") as log:
        subprocess.run(configure, cwd=build, stdout=log, stderr=subprocess.STDOUT, check=True)
    with (output / "build.log").open("w") as log:
        subprocess.run(["make", f"-j{args.jobs}", "install-libs", "install-headers"],
                       cwd=build, stdout=log, stderr=subprocess.STDOUT, check=True)
    shutil.copy(header, output / "include" / "libavcodec")
    shutil.copy(source / "COPYING.LGPLv2.1", output)
    config = (build / "config.h").read_text().splitlines()
    effective = {name: next(line.split(" ", 2)[2].strip('"') for line in config
                            if line.startswith(f"#define {name} "))
                 for name in ("FFMPEG_CONFIGURATION", "FFMPEG_LICENSE")}
    files = [*patches, header, output / "lib" / "libavcodec.a", output / "lib" / "libavutil.a",
             output / "COPYING.LGPLv2.1"]
    if args.with_file_io:
        files.append(output / "lib" / "libavformat.a")
    report = {"release": RELEASE, "source": f"https://ffmpeg.org/releases/{RELEASE}.tar.xz",
              "archive_sha256": ARCHIVE_SHA256, "configure": configure, **effective,
              "file_io": args.with_file_io,
              "sha256": {p.name: digest(p) for p in files}}
    (output / "ooa-backend.json").write_text(json.dumps(report, indent=2) + "\n")
    print(output / "ooa-backend.json")


if __name__ == "__main__":
    main()

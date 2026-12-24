#!/usr/bin/env python3
"""Build the optional IAMF test reference from pinned FFmpeg sources.

The Opus tests compare identical packets against an independent decoder.
The AAC tests encode signals and compare the decoded PCM with this reference.
"""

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
# FFmpeg's Opus decoder resamples SILK output with libswresample.
OPUS_REFERENCE_OPTIONS = [
    "--disable-everything", "--disable-autodetect", "--disable-programs",
    "--disable-doc", "--disable-network", "--disable-avdevice", "--disable-avformat",
    "--disable-avfilter", "--disable-swscale", "--disable-asm",
    "--enable-decoder=opus", "--enable-encoder=aac", "--enable-decoder=aac",
]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


POSIX_TOOLS = ("sh", "make")
EXECUTABLE_SUFFIX = ".exe" if os.name == "nt" else ""


def msys_tools(path):
    """sh and make from the first directory of a PATH value that holds both
    (MSYS2's usr/bin; a MinGW make alone or Git's sh alone does not qualify), by file, or
    None. tools/build_sdk.py records this selection in its cache identity."""
    for directory in filter(None, path.split(os.pathsep)):
        found = {name: Path(directory) / f"{name}{EXECUTABLE_SUFFIX}" for name in POSIX_TOOLS}
        if all(tool.is_file() for tool in found.values()):
            return {name: str(tool) for name, tool in found.items()}
    return None


def posix_tools():
    """On Windows, FFmpeg's configure and Makefiles run in an MSYS2 shell with MSVC:
    sh and make come from msys_tools(), whose directory then precedes Windows' own
    find and sort. compat/windows/mslink calls the link.exe beside cl."""
    if os.name != "nt":
        return {name: name for name in POSIX_TOOLS}, dict(os.environ)
    path = os.environ.get("PATH", "")
    tools = msys_tools(path)
    if not tools:
        raise SystemExit("building FFmpeg with MSVC needs MSYS2's sh and make in one PATH directory")
    return tools, dict(os.environ, PATH=os.pathsep.join([str(Path(tools["sh"]).parent), path]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True,
                        help="empty or new directory for include/, lib/, source and build evidence")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--opus-reference", action="store_true", required=True,
                        help="build the test-only Opus decoder and AAC codec")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if digest(args.archive) != ARCHIVE_SHA256:
        parser.error(f"expected {RELEASE} archive SHA-256 {ARCHIVE_SHA256}")
    windows = os.name == "nt"
    objcopy = shutil.which("llvm-objcopy") if windows else None
    if windows and not objcopy:
        parser.error("building FFmpeg with MSVC needs llvm-objcopy on PATH to remove COFF debug records")
    output = args.output.resolve()
    if output.exists() and any(output.iterdir()):
        parser.error(f"output directory must be empty: {output}")
    output.mkdir(parents=True, exist_ok=True)
    tools, env = posix_tools()
    build = output / "build"
    build.mkdir()
    with tarfile.open(args.archive, "r:xz") as archive:
        # The exact release archive was authenticated above.
        archive.extractall(output, filter="data")
    # configure recognises ./src as a relative source tree, even without symlink
    # support. It stays valid when the cache publishes the finished prefix.
    source = build / "src"
    (output / RELEASE).rename(source)
    recipe = Path(__file__).resolve()
    files = [recipe]
    # MSVC builds use the DLL C runtime (-MD), as CMake's default for the libraries linked with them.
    platform_options = ["--toolchain=msvc", "--extra-cflags=-MD"] if windows else []
    # FFmpeg compiles the configure arguments into its libraries. Install one
    # level above build/ and omit the default debug maps of the static objects.
    configure = ["./src/configure", "--prefix=..", "--disable-debug", *OPUS_REFERENCE_OPTIONS, *platform_options]
    env.pop("DESTDIR", None)
    with (output / "configure.log").open("w") as log:
        subprocess.run([tools["sh"], *configure] if windows else configure, cwd=build, env=env, stdout=log,
                       stderr=subprocess.STDOUT, check=True)
    if windows:
        # MSVC can expand __FILE__ in included headers to an absolute path
        # even with a relative source name. Pass the same trim as the CMake
        # builds through CL so the path stays out of FFMPEG_CONFIGURATION.
        env["CL"] = f'-d1trimfile:"{build}" {env.get("CL", "")}'.rstrip()
    with (output / "build.log").open("w") as log:
        subprocess.run([tools["make"], f"-j{args.jobs}", "install-libs", "install-headers"],
                       cwd=build, env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
    shutil.copy(source / "COPYING.LGPLv2.1", output)
    config = (build / "config.h").read_text().splitlines()
    effective = {name: next(line.split(" ", 2)[2].strip('"') for line in config
                            if line.startswith(f"#define {name} "))
                 for name in ("FFMPEG_CONFIGURATION", "FFMPEG_LICENSE")}
    libraries = ["avcodec", "avutil", "swresample"]
    template = "{}.lib" if windows else "lib{}.a"
    artifacts = [output / "lib" / template.format(name) for name in libraries]
    if objcopy:
        # MSVC can retain absolute object names in CodeView .debug$S even
        # in Release. Strip before hashing so consumers link the recorded bytes.
        for path in artifacts:
            subprocess.run([objcopy, "--strip-debug", str(path)], check=True)
    files.extend([*artifacts, output / "COPYING.LGPLv2.1"])
    # System libraries the static archives need, as configure found them.
    extralibs = {}
    for line in (build / "ffbuild" / "config.mak").read_text().splitlines():
        for unit in libraries:
            if line.startswith(f"EXTRALIBS-{unit}="):
                extralibs[unit] = line.split("=", 1)[1].split()
    report = {"release": RELEASE, "source": f"https://ffmpeg.org/releases/{RELEASE}.tar.xz",
              "archive_sha256": ARCHIVE_SHA256, "source_patches": [], "configure": configure, **effective,
              "opus_reference": True, "extralibs": extralibs,
              "sha256": {p.name: digest(p) for p in files}}
    (output / "ooa-backend.json").write_text(json.dumps(report, indent=2) + "\n")
    print(output / "ooa-backend.json")


if __name__ == "__main__":
    main()

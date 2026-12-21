#!/usr/bin/env python3
"""Build the pinned scalar E-AC-3 and DTS channel backend from a local archive.
The backend also holds FFmpeg's AAC decoder, which libiamf decodes IAMF's AAC-LC
substreams with when its recipe is given this prefix (third_party/iamf).

With --opus-reference, the same release builds the reference codecs of the
IAMF tests instead: FFmpeg's own Opus decoder, an implementation independent
of libopus that the Opus tests decode the same packets with, and FFmpeg's AAC
encoder and decoder, which the AAC tests encode their streams with and decode
the same packets with. It is a test input only, never linked into the library
or the CLI."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile


RELEASE = "ffmpeg-9.0.2"
ARCHIVE_SHA256 = "8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e"
OPTIONS = [
    "--disable-everything", "--disable-autodetect", "--disable-programs",
    "--disable-doc", "--disable-network", "--disable-avdevice",
    "--disable-avfilter", "--disable-swresample", "--disable-swscale", "--disable-asm",
    "--enable-decoder=eac3", "--enable-parser=ac3", "--enable-decoder=aac", "--enable-decoder=dca",
]
# FFmpeg's Opus decoder resamples SILK output with libswresample.
OPUS_REFERENCE_OPTIONS = [
    "--disable-everything", "--disable-autodetect", "--disable-programs",
    "--disable-doc", "--disable-network", "--disable-avdevice", "--disable-avformat",
    "--disable-avfilter", "--disable-swscale", "--disable-asm",
    "--enable-decoder=opus", "--enable-encoder=aac", "--enable-decoder=aac",
]
FILE_IO_OPTIONS = [
    "--enable-avformat", "--enable-protocol=file", "--enable-decoder=truehd",
    "--enable-demuxer=ac3,eac3,mov,matroska,wav", "--enable-muxer=wav",
    "--enable-encoder=pcm_f32le",
]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


POSIX_TOOLS = ("sh", "make", "patch")
EXECUTABLE_SUFFIX = ".exe" if os.name == "nt" else ""


def msys_tools(path):
    """sh, make and patch from the first directory of a PATH value that holds all three
    (MSYS2's usr/bin; a MinGW make alone or Git's sh alone does not qualify), by file, or
    None. tools/build_sdk.py records this selection in its cache identity."""
    for directory in filter(None, path.split(os.pathsep)):
        found = {name: Path(directory) / f"{name}{EXECUTABLE_SUFFIX}" for name in POSIX_TOOLS}
        if all(tool.is_file() for tool in found.values()):
            return {name: str(tool) for name, tool in found.items()}
    return None


def posix_tools():
    """On Windows, FFmpeg's configure and Makefiles run in an MSYS2 shell with MSVC:
    sh, make and patch come from msys_tools(), whose directory then precedes Windows' own
    find and sort. compat/windows/mslink calls the link.exe beside cl."""
    if os.name != "nt":
        return {name: name for name in POSIX_TOOLS}, dict(os.environ)
    path = os.environ.get("PATH", "")
    tools = msys_tools(path)
    if not tools:
        raise SystemExit("building FFmpeg with MSVC needs MSYS2's sh, make and patch in one PATH directory")
    return tools, dict(os.environ, PATH=os.pathsep.join([str(Path(tools["sh"]).parent), path]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True,
                        help="empty or new directory for include/, lib/, source and build evidence")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--macos-shared", action="store_true",
                        help="build replaceable macOS dylibs with @rpath install names")
    profile = parser.add_mutually_exclusive_group()
    profile.add_argument("--with-file-io", action="store_true",
                         help="include local media demuxing and float WAVE export")
    profile.add_argument("--opus-reference", action="store_true",
                         help="build only the reference codecs of the IAMF tests: FFmpeg's Opus decoder "
                              "and AAC encoder and decoder")
    args = parser.parse_args()
    if args.macos_shared and (sys.platform != "darwin" or args.opus_reference):
        parser.error("--macos-shared requires a macOS decoder build")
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
    inputs = Path(__file__).resolve().parents[1] / "third_party" / "ffmpeg"
    # Keep the exact modifications alongside their corresponding source.
    materials = output / "ooa-inputs"
    materials.mkdir()
    patch_names = ["opus-hybrid-delay.patch"] if args.opus_reference else ["eac3-observer.patch"]
    if args.with_file_io:
        patch_names.append("matroska-padding.patch")
    if args.macos_shared:
        patch_names.append("macos-exports.patch")
    patches = [Path(shutil.copy(inputs / name, materials)) for name in patch_names]
    header = None if args.opus_reference else Path(shutil.copy(inputs / "ooa_eac3.h", materials))
    for patch in patches:
        with patch.open("rb") as data:
            subprocess.run([tools["patch"], "-p1"], cwd=source, stdin=data, env=env, check=True)
    if header:
        shutil.copy(header, source / "libavcodec")
    if args.opus_reference:
        options = OPUS_REFERENCE_OPTIONS
    else:
        options = [*OPTIONS, *(FILE_IO_OPTIONS if args.with_file_io else ["--disable-avformat"])]
    # MSVC builds use the DLL C runtime (-MD), as CMake's default for the libraries linked with them.
    platform_options = ["--toolchain=msvc", "--extra-cflags=-MD"] if windows else []
    if args.macos_shared:
        platform_options = ["--disable-static", "--enable-shared", "--install-name-dir=@rpath",
                            "--extra-ldflags=-Wl,-rpath,@loader_path"]
    # FFmpeg compiles the configure arguments into its libraries. Install one
    # level above build/ and omit the default debug maps of the static objects.
    configure = ["./src/configure", "--prefix=..", "--disable-debug", *options, *platform_options]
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
    if header:
        shutil.copy(header, output / "include" / "libavcodec")
    shutil.copy(source / "COPYING.LGPLv2.1", output)
    config = (build / "config.h").read_text().splitlines()
    effective = {name: next(line.split(" ", 2)[2].strip('"') for line in config
                            if line.startswith(f"#define {name} "))
                 for name in ("FFMPEG_CONFIGURATION", "FFMPEG_LICENSE")}
    libraries = ["avcodec", "avutil"]
    if args.with_file_io:
        libraries.append("avformat")
    if args.opus_reference:
        libraries.append("swresample")
    template = "lib{}.dylib" if args.macos_shared else "{}.lib" if windows else "lib{}.a"
    artifacts = [output / "lib" / template.format(name) for name in libraries]
    if objcopy:
        # MSVC can retain absolute object names in CodeView .debug$S even
        # in Release. Strip before hashing so consumers link the recorded bytes.
        for path in artifacts:
            subprocess.run([objcopy, "--strip-debug", str(path)], check=True)
    files = [*patches, *([header] if header else []), *artifacts, output / "COPYING.LGPLv2.1"]
    # System libraries the static archives need, as configure found them.
    extralibs = {}
    for line in (build / "ffbuild" / "config.mak").read_text().splitlines():
        for unit in ("avcodec", "avformat", "swresample", "avutil"):
            if line.startswith(f"EXTRALIBS-{unit}="):
                extralibs[unit] = line.split("=", 1)[1].split()
    report = {"release": RELEASE, "source": f"https://ffmpeg.org/releases/{RELEASE}.tar.xz",
              "archive_sha256": ARCHIVE_SHA256, "configure": configure, **effective,
              "file_io": args.with_file_io, "opus_reference": args.opus_reference, "extralibs": extralibs,
              "sha256": {p.name: digest(p) for p in files}}
    if args.macos_shared:
        report["linkage"] = "macos-shared"
        report["sha256"]["build_ffmpeg_backend.py"] = digest(Path(__file__))
        install_names = {}
        for item in artifacts:
            identity = subprocess.check_output(["otool", "-D", item], text=True).splitlines()[1]
            name = Path(identity).name
            if identity != "@rpath/" + name or not item.samefile(item.parent / name):
                raise SystemExit(f"invalid dynamic library install name for {item.name}: {identity}")
            install_names[item.name] = identity
        report["install_names"] = install_names
    (output / "ooa-backend.json").write_text(json.dumps(report, indent=2) + "\n")
    print(output / "ooa-backend.json")


if __name__ == "__main__":
    main()

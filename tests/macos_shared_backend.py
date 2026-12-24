#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the same relocated consumers with the original and a rebuilt macOS FFmpeg."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from fixtures.mpegh_bed import compare, config, frames, reference
from mpegh_bed import mhas


def exercise(sdk, replacement):
    tests = Path(__file__).resolve().parent
    manifest = json.loads((sdk / "share/OpenObjectAudio/licenses/manifest.json").read_bytes())
    ffmpeg = manifest.get("FFmpeg") or manifest.get("OpenObjectAudioIO", {}).get("FFmpeg")
    if not ffmpeg:
        ffmpeg = json.loads((sdk / "share/OpenObjectAudio/cli-licenses/ffmpeg.json").read_bytes())
    if ffmpeg.get("linkage") != "macos-shared" or "etsi" not in manifest:
        raise ValueError("expected a shared FFmpeg SDK with JOC")
    with tempfile.TemporaryDirectory() as directory:
        dest = Path(directory).resolve() / "moved SDK"
        lib, tools = dest / "lib", dest / "bin"
        lib.mkdir(parents=True)
        tools.mkdir()
        consumer = tools / "consumer"
        subprocess.run(["cc", "-std=c11", "-I", sdk / "include", tests / "c_api_tests.c",
                        "-o", consumer, "-L", sdk / "lib", "-looa", "-Wl,-rpath,@executable_path/../lib"],
                       check=True)
        shutil.copy(sdk / "lib/libooa.0.dylib", lib)
        io_host = tools / "io_host"
        if "OpenObjectAudioIO" in manifest:
            subprocess.run(["cc", "-std=c11", "-I", sdk / "include", tests / "io_host.c",
                            "-o", io_host, "-L", sdk / "lib", "-looa", "-looa_io",
                            "-Wl,-rpath,@executable_path/../lib"], check=True)
            shutil.copy(sdk / "lib/libooa_io.0.dylib", lib)
        cli = tools / "ooa"
        if (sdk / "bin/ooa").is_file():
            shutil.copy(sdk / "bin/ooa", tools)
        transport = sdk / "lib/libooa_transport_host.1.dylib"
        if cli.exists() and transport.is_file():
            shutil.copy(transport, lib)
            (dest / "bed.mhas").write_bytes(mhas(config(19), *frames(19)))

        def run(*args):
            env = {k: v for k, v in os.environ.items() if not k.startswith("DYLD_")}
            proc = subprocess.run(args, env=dict(env, DYLD_PRINT_LIBRARIES="1"), capture_output=True, text=True)
            if proc.returncode:
                raise RuntimeError(proc.stderr)
            # A stray build RPATH or second copy of the backend can hide a broken relocation.
            for key, identity in ffmpeg["install_names"].items():
                name = Path(identity).name
                loaded = [line for line in proc.stderr.splitlines()
                          if line.startswith("dyld[") and line.endswith("/" + name)]
                if args[0] == consumer and "FFmpeg" not in manifest:
                    if loaded:
                        raise RuntimeError(f"native C consumer loaded {name}: {loaded}")
                    continue
                if len(loaded) != 1 or not loaded[0].endswith(str(lib / name)):
                    raise RuntimeError(f"unexpected runtime libraries for {args[0]}: {name}: {loaded}")

        def check():
            room = tests / "c_api_room.ec3"
            run(consumer, tests / "c_api_mono.ac3", room)
            if io_host.exists():
                run(io_host, room)
            if cli.exists():
                run(cli, "render", room, "--target", "5.1", "-o", dest / "room.wav", "--overwrite")
            if cli.exists() and transport.is_file():
                out = dest / "bed.f32le"
                run(cli, "streams", "decode", "mpegh-fd", dest / "bed.mhas", out)
                compare(19, out.read_bytes(), reference(19))
                out.unlink()

        for key, identity in ffmpeg["install_names"].items():
            name = Path(identity).name
            data = (sdk / "lib" / name).read_bytes()
            if hashlib.sha256(data).hexdigest() != ffmpeg["sha256"][key]:
                raise ValueError(f"installed SDK differs from its receipt: {name}")
            (lib / name).write_bytes(data)
        check()

        if replacement is not None:
            changed = False
            for key, identity in ffmpeg["install_names"].items():
                source = replacement / "lib" / key
                actual = subprocess.check_output(["otool", "-D", "-X", source], text=True).strip()
                if actual != identity:
                    raise ValueError(f"unexpected ABI install name for {key}: {actual}")
                data = source.read_bytes()
                changed |= hashlib.sha256(data).hexdigest() != ffmpeg["sha256"][key]
                (lib / Path(identity).name).write_bytes(data)
            if not changed:
                raise ValueError("supply a modified FFmpeg build")
            check()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk", type=Path, required=True)
    parser.add_argument("--replacement", type=Path, help="prefix containing an ABI-compatible modified FFmpeg build")
    args = parser.parse_args()
    exercise(args.sdk, args.replacement)

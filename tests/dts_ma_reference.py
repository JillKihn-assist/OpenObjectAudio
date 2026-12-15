# SPDX-License-Identifier: Apache-2.0
"""Compare native Core-backed XLL beds and Type IV carriers with an external FFmpeg."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

from streams_oracle import exact, worker


def reference(ffmpeg, data, channels, core=False):
    flags = ["-core_only", "1"] if core else []
    raw = subprocess.check_output([ffmpeg, "-nostdin", "-v", "error", "-flags", "+bitexact",
                                   *flags, "-f", "dts", "-i", "pipe:0", "-f", "f32le", "pipe:1"], input=data)
    if channels == 8:
        # Native 7.1 puts side speakers before the rear pair.
        return b"".join(raw[i:i+16] + raw[i+24:i+32] + raw[i+16:i+24] for i in range(0, len(raw), 32))
    return raw


def compare(args, root):
    def source(name):
        return (root / (name + ".dts")).read_bytes()

    def decode(data):
        return worker(args.tool, "dts-xll-core", data, "decode")[0]

    def burst(name, clock, ticks, lanes):
        data = source(name)
        # Four IEC 60958 frames per HBR carrier frame, one for two lanes.
        wire = subprocess.check_output([args.ffmpeg, "-nostdin", "-v", "error", "-f", "dts",
                                        "-i", "pipe:0", "-c:a", "copy", "-dtshd_rate", str(clock * 2 * lanes),
                                        "-f", "spdif", "pipe:1"], input=data)
        mode = "dts-hd" if lanes == 8 else "dts-hd-2ch"
        exact(f"{mode} {name}", worker(args.tool, mode, data), wire, 3 * 4 * ticks * 2 * lanes)

    for clock in (32000, 44100, 48000):
        for suffix in ("", "-split"):
            burst(f"ma-{clock*2}{suffix}", clock, 512, 2)
            burst(f"ma-{clock*2}{suffix}", clock, 512, 8)
            burst(f"ma-{clock*4}{suffix}", clock, 512, 8)
    for ticks in (512, 1024, 2048, 4096):
        burst(f"ma-ticks-{ticks}", 48000, ticks, 2)

    for name, channels, frames in (("bed-only", 8, 512), ("fixed", 8, 1536), ("ma-stereo", 2, 2048),
                                   ("ma-96000", 2, 3072), ("ma-192000", 2, 6144),
                                   ("ma-xch", 8, 1536), ("ma-x96", 1, 3072)):
        data = source(name)
        exact(name, decode(data), reference(args.ffmpeg, data, channels), 4 * channels * frames)

    # At cold start FFmpeg 9.1 may output one extra Core interval. Check
    # both intervals independently, including the first lossless samples.
    for name, channels, start in (("residual", 8, 0), ("ma-split", 2, 1)):
        data = source(name) * (3 if name == "residual" else 1)
        pcm = decode(data)
        other = reference(args.ffmpeg, data, channels)
        core = reference(args.ffmpeg, data, 6 if channels == 8 else 2, core=True)
        size = 512 * channels * 4
        if name == "residual":
            # Only C is differential. Coded order is C L R LFE Ls Rs Lb Rb.
            first = bytearray()
            for i, frame in enumerate(struct.iter_unpack("<6f", core[:512*6*4])):
                values = [(k * 1301 + i) * (-1 if i % 2 else 1) / (1 << 23) for k in (2, 3, 1, 4, 5, 6, 7, 8)]
                values[2] += frame[2]
                first.extend(struct.pack("<8f", *values))
            exact("residual first AU", pcm[:size], first, size)
            fallback = b"".join(core[i:i+24] + bytes(8) for i in range(0, 512*24, 24))
        else:
            full = decode(source("ma-stereo"))
            exact("split scheduling", pcm, core[:size] + full[size:], 4 * size)
            fallback = core[size:2*size]
        begin, end = start * size, (start + 1) * size
        if other[begin:end] != pcm[begin:end]:
            exact(f"{name} FFmpeg fallback AU {start}", other[begin:end], fallback, size)
            exact(f"{name} remaining AUs", pcm[:begin] + pcm[end:], other[:begin] + other[end:], (2 + start) * size)
        else:
            exact(name, pcm, other, (3 + start) * size)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tool", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([args.fixture, tmp], check=True)
        compare(args, Path(tmp))

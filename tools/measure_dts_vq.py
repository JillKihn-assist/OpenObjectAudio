#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure DTS Core D.10 vectors and XLL's fixed LFE reference using synthetic audio."""
import argparse
import hashlib
import json
import math
import operator
from pathlib import Path
import struct
import subprocess


PIN = Path(__file__).resolve().parents[1] / "third_party/etsi/dts-pinned.json"


def header(subframes, hf=False):
    # TS 102 114 tables 5-1 and 5-21. Mono, 48 kHz, 32 blocks, perfect
    # reconstruction, HFLAG=0. Two bands, six-bit scale, five-bit allocation.
    return (f"{0x7ffe8001:032b}1111110{31:07b}{255:014b}{0:06b}{13:04b}{29:05b}"
            + "0" * 12 + f"01{7:04b}00{6:03b}" + "0" * 6
            + f"{subframes-1:04b}00000000{int(not hf):05b}00000{5:03b}{6:03b}" + "1" * 24)


def frame(bits):
    return int(bits.ljust(256 * 8, "0"), 2).to_bytes(256, "big")


def pulse(band, position=None, predictor=None):
    # ABITS=2 has unit steps. Four zero base-five digits encode as 312.
    # The second group applies the selected predictor to the preceding
    # four samples. Two final silent groups flush the synthesis filter.
    bits = header(4)
    for t in range(0, 32, 8):
        bits += "00000"
        bits += f"10{predictor:012b}" if predictor is not None and t == 8 else "00"
        bits += "0001000000" if band == 0 else "0000000010"
        bits += f"{46 if predictor is not None else 54:06b}"
        for start in (t, t + 4):
            value = 312
            if position is not None and start <= position < start + 4:
                value += 5 ** (position - start)
            bits += f"{value:010b}"
        bits += "1" * 16
    return frame(bits)


def high_band(index):
    # Four groups select all 32 time slots of the same 10-bit vector.
    return frame(header(1, hf=True) + "110000000000" + f"{48:06b}{index:010b}" + "1" * 16)


def decode(program, flags, frames):
    data = subprocess.check_output([program, "-nostdin", "-v", "error", "-xerror", *flags,
                                    "-f", "dts", "-i", "-", "-f", "f32le", "-"],
                                   input=b"".join(frames))
    return struct.unpack(f"<{1024 * len(frames)}f", data)


def projection(kernel, gain, values, offset):
    # The perfect-reconstruction impulse is orthogonal to its shifts
    # by whole 32-sample blocks. Measure the component at one such shift.
    segment = values[offset:offset + 512]
    dot = math.sumprod(kernel, segment) if hasattr(math, "sumprod") else sum(map(operator.mul, kernel, segment))
    raw = dot * gain
    code = round(raw)
    if abs(raw - code) > 0.2:
        raise ValueError(f"ambiguous vector element {raw:g} at sample {offset}")
    return code


def measure(program, flags):
    calibration = decode(program, flags, [pulse(0, 0), pulse(1, 0), pulse(0)])
    low, high = calibration[:512], calibration[1024:1536]
    # D.1.1: scale6[54] calibrates the filter. The probes use [46] and
    # [48] to keep the recursive output and the high band below clipping.
    low_gain = 8192 * 1096478 / (144544 * sum(x*x for x in low))
    high_gain = 16 * 1096478 / (239883 * sum(x*x for x in high))
    adpcm, hf = [], []
    for start in range(0, 4096, 128):
        # Four one-hot histories isolate the taps on the first predicted
        # sample. Later recursive values are orthogonal to that sample.
        frames = [pulse(0, 7 - k, i) for i in range(start, start + 128) for k in range(4)]
        pcm = decode(program, flags, frames)
        adpcm.extend(projection(low, low_gain, pcm, n + 8*32) for n in range(0, len(pcm), 1024))
    silence = pulse(0)
    for start in range(0, 1024, 128):
        frames = [f for i in range(start, start + 128) for f in (high_band(i), silence)]
        pcm = decode(program, flags, frames)
        hf.extend(projection(high, high_gain, pcm, n + t)
                  for n in range(0, len(pcm), 2048) for t in range(0, 1024, 32))
    if adpcm[0] != 9928:  # The numerical example in D.10.1.
        raise ValueError(f"expected first Q13 coefficient 9928, got {adpcm[0]}")
    return struct.pack("<16384h32768b", *adpcm, *hf)


def lfe_response(program):
    # AMODE=9, LFF=2, two groups of four LFE inputs. Primary bands
    # are silent. The first -128 at scale7[124] saturates at -2^23.
    def packet(first):
        bits = (f"{0x7ffe8001:032b}1111110{15:07b}{191:014b}{9:06b}{13:04b}{29:05b}"
                + "0"*10 + "1001" + f"{7:04b}" + "0"*11
                + "0001100" + "0"*25 + "00001"*5 + "0"*25 + "110"*10 + "1"*120)
        for value in (first, 0):
            bits += "0"*65 + f"{value:08b}" + "0"*24 + f"{124:08b}" + "1"*16
        return int(bits.ljust(192*8, "0"), 2).to_bytes(192, "big")

    raw = subprocess.check_output([program, "-nostdin", "-v", "error", "-xerror", "-cpuflags", "0",
                                   "-flags", "+bitexact", "-f", "dts", "-i", "-", "-f", "s32le", "-"],
                                  input=packet(128) + packet(0)*2)
    taps = [-(row[3] >> 8) for row in struct.iter_unpack("<6i", raw)]
    if len(taps) != 1536 or any(taps[512:]) or taps[:512] != taps[511::-1]:
        raise ValueError("unexpected fixed-point LFE impulse response")
    return struct.pack("<512i", *taps[:512])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--ffmpeg", default="ffmpeg", help="external PCM reference (tested with FFmpeg 9.1)")
    args = parser.parse_args()
    try:
        data = measure(args.ffmpeg, ["-flags", "+bitexact"])
        if data != measure(args.ffmpeg, ["-cpuflags", "0"]):
            raise ValueError("fixed-point and floating-point measurements disagree")
        data += lfe_response(args.ffmpeg)
        digest = hashlib.sha256(data).hexdigest()
        if digest != json.loads(PIN.read_text(encoding="utf-8"))["vq"]["sha256"]:
            raise ValueError(f"unrecognized DTS vector response SHA-256 {digest}")
        args.output.write_bytes(data)
        print(f"{args.output}: 4096 predictors, 1024 high-band vectors, 512 LFE taps, SHA-256 {digest}")
    except (OSError, subprocess.CalledProcessError, ValueError, ArithmeticError, struct.error) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()

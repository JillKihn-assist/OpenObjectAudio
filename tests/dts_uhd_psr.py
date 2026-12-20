# SPDX-License-Identifier: Apache-2.0
"""Compare DTS-UHD point objects with independent ETSI TS 103 584 calculations."""
import argparse
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from cli_tests import wave_with_fact

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import verify_audio  # noqa: E402


SPEAKERS = ["front_left", "front_right", "centre", "lfe", "surround_left", "surround_right"]
FRAME = struct.Struct("<6f")


def pan(code):
    # TS 103 491 §7.8.11.28.3. DTS angles increase to the right.
    angle = {47: -110, 193: 110}.get(code, 1.5 * (code - 120)) % 360
    # TS 103 584 Table 3 and §7.3.12. Mask 0x1f has no extra horizontal
    # speakers. On a shared edge the third component of §6.5.3 is zero.
    # Solve the remaining two components by the sine rule and normalize.
    ring = [(0, 2), (30, 1), (110, 5), (250, 4), (330, 0), (360, 2)]
    for (start, i), (end, j) in zip(ring, ring[1:]):
        if start <= angle < end:
            a = math.sin(math.radians(end - angle))
            b = math.sin(math.radians(angle - start))
            norm = math.hypot(a, b)
            gains = [0.] * 6
            gains[i], gains[j] = a / norm, b / norm
            return gains


def horizontal():
    """Generate both isolated objects and their sum before float32 conversion."""
    pcm = {name: bytearray() for name in ("7", "11", "mix")}
    # Closed form of TS 103 584 §5.2.4 for TS 103 491 §5.2.2.7 code 22.
    decay = [0.9978 ** n for n in range(1, 513)]
    previous = [0.] * 6
    for step in range(240):
        immediate = pan(step)
        target = pan((120 + 73 * step) % 240)
        delta = [old - new for old, new in zip(previous, target)]
        for n, k in enumerate(decay):
            # Reconstruct the two authored ramps directly from the sample
            # clock. Only the ramps restart at sync, the objects persist.
            t = (step % 24) * 512 + n
            x = (9000 + t) / 32768 * (-1 if t & 2 else 1)
            y = (3000 + t) / 32768 * (-1 if t & 1 else 1)
            a = [x * g for g in immediate]
            b = [y * (g + k * d) for g, d in zip(target, delta)]
            pcm["7"].extend(FRAME.pack(*a))
            pcm["11"].extend(FRAME.pack(*b))
            pcm["mix"].extend(FRAME.pack(*(u + v for u, v in zip(a, b))))
        previous = [g + decay[-1] * d for g, d in zip(target, delta)]
    return pcm


def virtual():
    # At each virtual speaker only its fold-down column contributes.
    # TS 103 584 Tables 34 and 60 give the same upper and lower weights.
    near, far = 10 ** (-0.4576 / 20), 10 ** (-10 / 20)
    norm = math.hypot(near, far)
    positions = [(1, 0, 0, 0, 0, 0), (0, 1, 0, 0, 0, 0),
                 (0, 0, 0, 0, near / norm, far / norm), (0, 0, 0, 0, far / norm, near / norm)]
    pcm = bytearray()
    for gains in positions * 2:
        for n in range(512):
            x = (9000 + n) / 32768 * (-1 if n & 2 else 1)
            pcm.extend(FRAME.pack(*(x * g for g in gains)))
    return {"7": pcm}


def check(args, root):
    subprocess.run([args.fixture, root, "--psr"], check=True)
    stream = "psr-virtual.dtsuhd" if args.virtual else "psr.dtsuhd"
    panner = ["--dts-panner", "psr-5.1"] if args.psr_51 else []
    cases = []
    fmt = struct.pack("<HHIIHHH", 3, 6, 48000, 48000 * FRAME.size, FRAME.size, 32, 0)
    for name, pcm in (virtual() if args.virtual else horizontal()).items():
        frames = len(pcm) // FRAME.size
        reference = root / f"reference-{name}.wav"
        reference.write_bytes(wave_with_fact(fmt, frames, pcm))
        selection = [] if name == "mix" else ["--dts-object", name]
        cases.append({
            "id": name, "input": {"path": stream},
            "command": ["render", "{input}", *selection, *panner, "--target", "5.1", "-o", "{output}"],
            "segments": [{"sample_rate": 48000, "samples": frames, "speakers": SPEAKERS,
                          "reference": {"kind": "independent", "wav": reference.name},
                          "pcm": {"mode": "tolerance", "max_abs_error": 1e-6, "rms_error": 1e-7}}],
            "metadata": [{"type": "frame", "path": "render.delay_samples", "equals": 0}],
        })
    manifest = root / "manifest.json"
    manifest.write_text(json.dumps({"schema_version": 1, "cases": cases}, indent=2), encoding="utf-8")
    report = verify_audio.run(manifest, [str(args.cli.resolve())], root / "actual")
    text = json.dumps(verify_audio.sanitize(report), indent=2)
    (root / "report.json").write_text(text, encoding="utf-8")
    if not report["ok"]:
        raise SystemExit(text)
    for case in report["cases"]:
        stats = case["segments"][0]["pcm"]
        print(case["id"], stats["compared_frames"], "frames, peak error", stats["max_abs_error"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--keep", type=Path, help="new directory for streams, references and reports")
    parser.add_argument("--psr-51", action="store_true", help="select the psr-5.1 DTS point panner")
    parser.add_argument("--virtual", action="store_true",
                        help="probe the predefined virtual speakers instead of the horizontal grid")
    options = parser.parse_args()
    if options.keep:
        options.keep.mkdir(parents=True)
        check(options, options.keep.resolve())
    else:
        with tempfile.TemporaryDirectory() as work:
            check(options, Path(work).resolve())

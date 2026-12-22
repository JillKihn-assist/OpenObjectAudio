#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Names the 9.1.6 outputs of a Dolby-encoded bed, slice by slice.

The source (tests/corpus/eac3-joc-9-1-6.json) is a 9.1.6 bed in which channel k
of L R C LFE Ls Rs Lrs Rrs Lw Rw Ltf Rtf Ltm Rtm Ltr Rtr plays alone in the k-th
0.1 s slice; the Dolby Encoding Engine coded it as E-AC-3 JOC. The installed CLI
renders it to 9.1.6 with the native renderer. In every slice the loudest output
must be the speaker of the channel that played, by a margin; the channel
identities come from the encoder's input order, not from this library. A slice
whose channel the encoder did not carry (the LFE tone lies above its low-pass)
may be silent everywhere.
"""

import argparse
import json
import math
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import verify_audio  # noqa: E402

SLICE = 4800  # 0.1 s at 48 kHz
SPEAKERS = ["front_left", "front_right", "centre", "lfe", "side_left", "side_right", "rear_left", "rear_right",
            "wide_left", "wide_right", "top_front_left", "top_front_right", "top_side_left", "top_side_right",
            "top_rear_left", "top_rear_right"]
# Slice k's source channel (encoder input order) and the 9.1.6 speaker it names.
SLICES = [("L", "front_left"), ("R", "front_right"), ("C", "centre"), ("LFE", "lfe"),
          ("Ls", "side_left"), ("Rs", "side_right"), ("Lrs", "rear_left"), ("Rrs", "rear_right"),
          ("Lw", "wide_left"), ("Rw", "wide_right"), ("Ltf", "top_front_left"), ("Rtf", "top_front_right"),
          ("Ltm", "top_side_left"), ("Rtm", "top_side_right"), ("Ltr", "top_rear_left"),
          ("Rtr", "top_rear_right")]
MAY_BE_SILENT = {"LFE"}


def render(cli, source, work, profile):
    work.mkdir(parents=True, exist_ok=True)
    wav = work / f"dee-916-{profile}.wav"
    subprocess.run([str(cli), "render", str(source), "--target", "9.1.6", "--native-profile", profile,
                    "--output", str(wav), "--overwrite"], check=True, stdout=subprocess.DEVNULL)
    rows = [json.loads(line) for line in Path(str(wav) + ".jsonl").read_text().splitlines()]
    segment, = (r for r in rows if r["type"] == "segment")
    names = [s["name"] for s in segment["speakers"]]
    if names != SPEAKERS:
        sys.exit(f"9.1.6 speakers {names}")
    with verify_audio.FloatWave(wav) as wave:
        if wave.channels != 16 or wave.sample_rate != 48000:
            sys.exit(f"{wave.channels} channels at {wave.sample_rate} Hz")
        planes = [[] for _ in range(16)]
        while data := wave.read(1 << 15):
            values = verify_audio.floats(data)
            for c in range(16):
                planes[c].extend(values[c::16])
    return planes


def identify(planes):
    """(source, expected, loudest, margin in dB to the next output, share of the slice energy) per slice."""
    total = [sum(p[n] * p[n] for p in planes) for n in range(len(planes[0]))]
    loud = max(total)
    # The first slice's onset, without assuming which output carries it.
    onset = next(n for n, e in enumerate(total) if e > 1e-4 * loud)
    results = []
    for k, (source, expected) in enumerate(SLICES):
        # The middle of the slice, clear of its 10 ms ramps and of the onset estimate.
        begin, end = onset + k * SLICE + SLICE // 4, onset + k * SLICE + 3 * SLICE // 4
        energy = sorted(((sum(v * v for v in planes[c][begin:end]), SPEAKERS[c]) for c in range(16)), reverse=True)
        whole = sum(e for e, _ in energy)
        if whole < 1e-6 * loud * (end - begin):
            results.append((source, expected, None, None, None))
            continue
        margin = 10 * math.log10(energy[0][0] / max(energy[1][0], 1e-30))
        results.append((source, expected, energy[0][1], margin, energy[0][0] / whole))
    return onset, results


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--input", type=Path, required=True, help="dee_joc_916.ec3")
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--min-margin-db", type=float, default=10.0)
    args = parser.parse_args(argv)
    failures = []
    for profile in ("s420-s448-v2", "ooa-room-v1", "ooa-isf-reference-v1", "ooa-isf-916-approx-v1",
                    "ooa-isf-overlap-v1"):
        onset, results = identify(render(args.cli, args.input, args.work, profile))
        print(f"{profile}: first slice at sample {onset}")
        print("slice | source | expected | loudest | margin dB | share")
        for k, (source, expected, loudest, margin, share) in enumerate(results):
            if loudest is None:
                print(f"{k} | {source} | {expected} | silent | - | -")
                if source not in MAY_BE_SILENT:
                    failures.append(f"{profile}: slice {k} ({source}) is silent")
                continue
            print(f"{k} | {source} | {expected} | {loudest} | {margin:.1f} | {share:.4f}")
            if loudest != expected or margin < args.min_margin_db:
                failures.append(f"{profile}: slice {k} ({source}) loudest {loudest} by {margin:.1f} dB")
    for failure in failures:
        print(failure, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

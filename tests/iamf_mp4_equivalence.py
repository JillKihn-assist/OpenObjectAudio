#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Renders libiamf conformance vectors from their raw IA sequences and from
their MP4 encapsulations (tests/corpus/iamf-conformance.json) with the
installed CLI. The two renders of each presentation must be the same file,
byte for byte, with the same unit timeline. Every MP4 sample's duration must
be its unit's samples up to the end trim, and its decode time the unit's
first sample plus one offset for the whole track: iamf-tools writes the first
fragment's decode time as the pre-skip in test_000023_f.mp4 (its edit then
starts there too), which the CLI reports per unit and this script reports as
the track's offset. The 'roll' distance and the number of samples in its group
are printed as each file states them."""

import argparse
import json
import subprocess
import sys
from pathlib import Path

CASES = [
    ("test_000409.iamf", "test_000409_s.mp4", 42, "2.0"),
    ("test_000409.iamf", "test_000409_s.mp4", 43, "2.0"),
    ("test_000409.iamf", "test_000409_f.mp4", 42, "2.0"),
    ("test_000409.iamf", "test_000409_f.mp4", 43, "2.0"),
    ("test_000818.iamf", "test_000818_s.mp4", 42, "5.1.4"),
    ("test_000020.iamf", "test_000020_s.mp4", 42, "2.0"),
    ("test_000023.iamf", "test_000023_f.mp4", 42, "2.0"),
    ("test_000076.iamf", "test_000076_s.mp4", 42, "2.0"),
    ("test_000076.iamf", "test_000076_f.mp4", 42, "2.0"),
    ("test_000212.iamf", "test_000212_s.mp4", 42, "2.0"),
    # Scalable channel elements and mixed elements across unit lengths and trims.
    ("test_000036.iamf", "test_000036_s.mp4", 42, "5.1"),
    ("test_000036.iamf", "test_000036_f.mp4", 42, "5.1"),
    ("test_000402.iamf", "test_000402_s.mp4", 42, "5.1"),
    ("test_000402.iamf", "test_000402_f.mp4", 42, "5.1"),
    ("test_000086.iamf", "test_000086_f.mp4", 42, "2.0"),
    ("test_000049.iamf", "test_000049_s.mp4", 42, "5.1"),
    ("test_000049.iamf", "test_000049_f.mp4", 42, "5.1"),
    ("test_000087.iamf", "test_000087_s.mp4", 42, "5.1"),
    ("test_000087.iamf", "test_000087_f.mp4", 42, "5.1"),
    ("test_000123.iamf", "test_000123_s.mp4", 42, "7.1.4"),
    ("test_000123.iamf", "test_000123_f.mp4", 42, "binaural"),
]
TIMELINE = ("unit", "start_sample", "sample_count", "codec_valid", "written")


def render(cli, source, presentation, target, output):
    subprocess.run([str(cli), "render", str(source), "--presentation", str(presentation), "--target", target,
                    "--output", str(output), "--overwrite"], check=True, stdout=subprocess.DEVNULL)
    return [json.loads(line) for line in Path(str(output) + ".jsonl").read_text().splitlines()]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--corpus", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    args = parser.parse_args(argv)
    args.work.mkdir(parents=True, exist_ok=True)
    failures = []
    print("raw | mp4 | presentation | target | units | wave bytes equal | timeline equal | durations equal | "
          "decode time offset | roll distance (samples in the group)")
    for raw, mp4, presentation, target in CASES:
        a, b = args.work / f"{raw}-{presentation}.wav", args.work / f"{mp4}-{presentation}.wav"
        raw_rows = render(args.cli, args.corpus / raw, presentation, target, a)
        mp4_rows = render(args.cli, args.corpus / mp4, presentation, target, b)
        same_wave = a.read_bytes() == b.read_bytes()
        units = [r for r in raw_rows if r["type"] == "unit"], [r for r in mp4_rows if r["type"] == "unit"]
        same_timeline = len(units[0]) == len(units[1]) and all(
            all(x[key] == y[key] for key in TIMELINE) for x, y in zip(*units))
        track = next(r for r in mp4_rows if r["type"] == "container")
        offsets, durations = set(), True
        for unit in units[1]:
            sample, end = unit["container"], unit["codec_valid"]["end"]
            end = unit["sample_count"] if end is None else end
            # Decode times and durations in the track's timescale, units at 48 kHz.
            offsets.add(sample["decode_time"] * 48000 - unit["start_sample"] * track["timescale"])
            durations &= sample["duration"] * 48000 == end * track["timescale"]
        offset = offsets.pop() / track["timescale"] if len(offsets) == 1 else None
        implied = ", implied" if track.get("roll_implied") else ""
        roll = f"{track.get('roll_distance')} ({track.get('roll_samples')} of {track.get('samples')}{implied})"
        print(f"{raw} | {mp4} | {presentation} | {target} | {len(units[1])} | {same_wave} | {same_timeline} | "
              f"{durations} | {offset} | {roll}")
        if not same_wave or not same_timeline or not durations or offset is None or mp4_rows[0].get("format") != "iamf-mp4":
            failures.append(f"{mp4} presentation {presentation}")
    for failure in failures:
        print(f"differs: {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())

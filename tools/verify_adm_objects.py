#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# /// script
# requires-python = ">=3.10,<3.13"
# dependencies = [
#   "ear @ https://github.com/ebu/ebu_adm_renderer/archive/5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3.tar.gz#sha256=9fcb54bb4246ed41316334874a0ae69b4339965dfb58f896439109917e81359d",
#   "numpy==1.26.4", "scipy==1.13.1", "lxml==6.2.1",
# ]
# ///
"""Compare dynamic ADM Objects from stock EBU libadm 0.14 and libbw64 0.10.

Build with Boost 1.92 (BSL-1.0) and the two Apache-2.0 archives named by
SHA-256 from third_party/{adm,bw64}/pinned.json. The author links neither
OOA nor its patched libraries. It writes RIFF with CHNA before PCM and AXML
after PCM. Only the fractional time cases need an added ADM version attribute.
The first uv run downloads the Python EAR (BSD-3-Clause-Clear) test dependencies.

cmake -S tools/adm_interop -B build/author -DMATERIALS=/path/to/archives -DCMAKE_BUILD_TYPE=Release
cmake --build build/author --parallel
uv run --python 3.12 tools/verify_adm_objects.py --author build/author/adm_objects_author --ooa /path/to/sdk/bin/ooa
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

from attr import evolve
from ear.cmdline.render_file import OfflineRenderDriver
from ear.fileio import openBw64Adm
import numpy as np
from scipy.io import wavfile

from verify_adm_interop import RATE, TARGETS, verify_speakers


FRAMES = 5123


def reference(source, system):
    driver = OfflineRenderDriver(target_layout=system, speakers_file=None, output_gain_db=0.,
                                 fail_on_overload=True, enable_block_duration_fix=False)
    layout, _, _ = driver.load_output_layout()
    # Keep BS.2051 identities and nominal coordinates. The physical azimuths
    # in the OOA layouts are +/-30 front and +/-135 rear in the upper layer.
    azimuths = {"U+110": 135., "U-110": -135., "U+045": 30., "U-045": -30.}
    channels = [evolve(c, polar_position=(azimuths[c.name], 30., 1.)) if c.name in azimuths else c
                for c in layout.channels]
    layout = evolve(layout, channels=channels)
    with openBw64Adm(source) as reader:
        reader.adm.validate()
        pcm = np.concatenate(list(driver.render_input_file(reader, layout)))
    # EAR and OOA use different denominators for signed 24-bit PCM.
    return pcm * ((2**23 - 1) / 2**23), layout.channel_names


def front_pair(case):
    """Closed form for the two front-speaker crossings, independent of both readers."""
    n = np.arange(FRAMES)

    def envelope(t):
        # Full second block ramp, 10 ms third block ramp, immediate fourth block.
        knots = [0., 1009.5, 2527.5, 3007.5]
        left = np.interp(t, knots, [1., 1., 0., .5])
        right = np.interp(t, knots, [0., 0., .75, 0.])
        gains = np.column_stack((left, right))
        gains[t >= 4072.5] = [0., .125]
        gains[(t < 0) | (t >= 5011.5)] = 0.
        return gains

    polar = (n * 787 % 1999 - 999) / 8192.
    cube = (n * 499 % 2017 - 1008) / 8192.
    if case == "fractional":
        polar *= .5
        cube *= .25
    return envelope(n - 37.5) * polar[:, None] + envelope(n - 63.)[:, ::-1] * cube[:, None]


def verify_trace(output, case):
    with output.with_suffix(".wav.jsonl").open(encoding="utf-8") as sidecar:
        rows = list(map(json.loads, sidecar))
    bindings = {r["element_id"]: r for r in rows if r["type"] == "binding"}
    np.testing.assert_equal(sorted((r["track_uid"], r["physical_track"], r["chna_row"])
                                   for r in bindings.values()),
                            [("ATU_00000001", 2, 0), ("ATU_00000002", 1, 1)])

    def endpoint(update, key):
        part = update[f"{key}_fraction"]
        return update[f"{key}_sample"] - (part[0] / part[1] if part else 0)

    # A ramp may span several frames. Its original endpoints must stay fixed.
    motion = {(bindings[u["element_id"]]["physical_track"], endpoint(u, "begin"), endpoint(u, "end"),
               tuple(u["last"]["position"]), u["last"]["gain"])
              for r in rows if r["type"] == "frame" for u in r["updates"]}
    intervals = [(0., 0.), (1009.5, 2527.5), (2527.5, 3007.5), (4072.5, 4072.5)]
    if case == "spatial":
        polar = [(30, 0, 1), (-65, 12, 1), (100, 24, 1), (-135, 36, 1)]
        cube = [(.625, .75, 0), (-.625, .25, .25), (.625, -.25, .5), (-.625, -.75, .75)]
    else:
        polar = [(30, 0, 1), (-30, 0, 1)] * 2
        cube = [(1, 1, 0), (-1, 1, 0)] * 2
    expected = []
    for track, start, positions, level in [(1, 63., cube, .25), (2, 37.5, polar, .5)]:
        gain = 1. if case == "decimal" else level
        for (a, b), pos, block in zip(intervals, positions, [1., .75, .5, .125], strict=True):
            expected.append((track, start + a, start + b, pos, gain * block))
    np.testing.assert_equal(sorted(motion), expected)


def run(author, ooa, folder):
    subprocess.run([author, folder], check=True)
    for case in ("decimal", "fractional", "spatial"):
        source = folder / f"{case}.wav"
        result = {"case": case, "frames": FRAMES, "sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
                  "ear_max_abs": {}}
        for target, system in TARGETS.items():
            output = folder / f"{case}-{target}.wav"
            subprocess.run([ooa, "render", source, "--adm-cartesian", "allocentric",
                            "--target", target, "--output", output], check=True)
            rate, actual = wavfile.read(output)
            expected, labels = reference(source, system)
            verify_speakers(output, labels)
            verify_trace(output, case)
            np.testing.assert_equal((rate, actual.shape), (RATE, (FRAMES, len(labels))))
            np.testing.assert_allclose(actual, expected, atol=3e-8, rtol=0., equal_nan=False, err_msg=str(output))
            result["ear_max_abs"][target] = float(np.max(np.abs(actual - expected)))
            if case != "spatial":
                model = np.zeros(actual.shape)
                model[:, :2] = front_pair(case)
                np.testing.assert_allclose(actual, model, atol=3e-8, rtol=0., equal_nan=False, err_msg=str(output))
                result.setdefault("formula_max_abs", {})[target] = float(np.max(np.abs(actual - model)))
        print(json.dumps(result), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--author", required=True, type=Path)
    parser.add_argument("--ooa", required=True, type=Path)
    parser.add_argument("--output", type=Path, help="new directory for inputs, renders and sidecars")
    args = parser.parse_args()
    if args.output:
        run(args.author, args.ooa, args.output)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            run(args.author, args.ooa, Path(tmp) / "objects")

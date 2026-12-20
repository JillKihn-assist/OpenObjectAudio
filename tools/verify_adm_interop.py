#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# /// script
# requires-python = ">=3.10,<3.13"
# dependencies = [
#   "ear @ https://github.com/ebu/ebu_adm_renderer/archive/5bb17b4278e8e67f24f90efb7a81a8aea7aed4f3.tar.gz#sha256=9fcb54bb4246ed41316334874a0ae69b4339965dfb58f896439109917e81359d",
#   "numpy==1.26.4", "scipy==1.13.1", "lxml==6.2.1",
# ]
# ///
"""Compare EBU EAR and ooa on synthetic BS.2076-2 BW64 files written by EAR.

The optional test uses the pinned EBU EAR commit (BSD-3-Clause-Clear) for
ADM construction, AXML/CHNA serialization, BW64 writing and offline rendering.
The first run downloads the test dependencies. Pass --output DIR to retain
the authored inputs, float32 renders and JSONL sidecars in a new directory.

uv run --python 3.12 tools/verify_adm_interop.py --ooa /path/to/sdk/bin/ooa
"""
import argparse
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

import numpy as np
from ear.cmdline.render_file import OfflineRenderDriver
from ear.fileio import openBw64, openBw64Adm
from ear.fileio.adm import elements as e
from ear.fileio.adm.builder import ADMBuilder
from ear.fileio.adm.chna import populate_chna_chunk
from ear.fileio.adm.generate_ids import generate_ids
from ear.fileio.adm.time_format import FractionalTime
from ear.fileio.adm.xml import adm_to_xml
from ear.fileio.bw64.chunks import ChnaChunk, FormatInfoChunk
from lxml import etree
from scipy.io import wavfile


RATE = 48000
TARGETS = {"2.0": "0+2+0", "5.1": "0+5+0", "7.1": "0+7+0",
           "5.1.2-top-front": "2+5+0", "5.1.4": "4+5+0", "7.1.4": "4+7+0"}
# EAR writes time values without zero padding. Exercise both long and short
# numerators as well as decimal seconds on the same two-block programme.
CLOCKS = {
    "cartesian": (FractionalTime(12000, RATE), FractionalTime(24000, RATE), FractionalTime(12000, RATE)),
    "decimal": (Fraction(0), Fraction(1, 10), Fraction(1, 10)),
    "fractional": (FractionalTime(0, RATE), FractionalTime(4800, RATE), FractionalTime(4800, RATE)),
}
MATRICES = ("direct", "direct_applied", "chain", "encoded", "decoded")


def cartesian(builder, times):
    first, second, duration = times

    def block(start, x, y, z, **kwargs):
        position = e.DirectSpeakerCartesianPosition(x, e.BoundCoordinate(y), e.BoundCoordinate(z), **kwargs)
        return e.AudioBlockFormatDirectSpeakers(position=position, rtime=start, duration=duration,
                                                gain=1.0 if start == first else .5)

    edge = e.ScreenEdgeLock(horizontal="right")
    channels = [
        [block(first, e.BoundCoordinate(-1.), 1., 0.),
         block(second, e.BoundCoordinate(.5, 0., 1.), 1., 0.)],
        [block(first, e.BoundCoordinate(1.), -1., 1.),
         block(second, e.BoundCoordinate(-.5), .75, .5, screenEdgeLock=edge)],
        [block(first, e.BoundCoordinate(-.25), .5, .25),
         block(second, e.BoundCoordinate(.25), -.5, .75)],
    ]
    builder.create_item_multichannel(e.TypeDefinition.DirectSpeakers, [1, 2, 0], "Cube", channels)
    return int((second + duration) * RATE)


def matrix(builder, case):
    stereo = builder.adm["AP_00010002"]

    def stage(name, inputs, rows, **options):
        pack = builder.create_pack(type=e.TypeDefinition.Matrix, audioPackFormatName=name, **options)
        for i, row in enumerate(rows):
            terms = [e.MatrixCoefficient(inputChannelFormat=channel, gain=gain, delay=delay)
                     for channel, (gain, delay) in zip(inputs.audioChannelFormats, row)]
            output = stereo.audioChannelFormats[i] if pack.outputPackFormat else None
            block = e.AudioBlockFormatMatrix(matrix=terms, outputChannelFormat=output, gain=.75)
            builder.create_channel(pack, type=e.TypeDefinition.Matrix, audioChannelFormatName=f"{name}{i}",
                                   audioBlockFormats=[block])
        return pack

    # Row entries are (linear gain, milliseconds). The two physical tracks are reversed.
    direct = case.startswith("direct")
    first = stage("Mix", stereo, [[(.5, .125), (-.25, 0.)], [(.25, 0.), (.75, .25)]],
                  inputPackFormat=stereo, outputPackFormat=stereo if direct else None)
    last = first if direct else stage("Decode", first, [[(.75, 0.), (.5, .125)], [(-.25, .25), (.5, 0.)]],
                                      encodePackFormats=[first], outputPackFormat=stereo)
    builder.create_object(audioObjectName=case, audioPackFormats=[last])
    source = {"encoded": first, "decoded": last, "direct_applied": last}.get(case, stereo)
    for index, channel in enumerate(source.audioChannelFormats):
        builder.create_track_uid(trackIndex=2 - index, audioChannelFormat=channel,
                                 audioPackFormat=first if source is stereo else last)


def write_bw64(path, case):
    builder = ADMBuilder.for_version(2)
    builder.load_common_definitions()
    builder.create_programme(audioProgrammeName="Interop")
    builder.create_content(audioContentName="Synthetic")
    if case in CLOCKS:
        frames = cartesian(builder, CLOCKS[case])
    else:
        matrix(builder, case)
        frames = 9600
    adm = builder.adm
    generate_ids(adm)
    adm.validate()
    chna = ChnaChunk()
    populate_chna_chunk(chna, adm)
    axml = etree.tostring(adm_to_xml(adm))
    channels = len(adm.audioTrackUIDs)
    fmt = FormatInfoChunk(formatTag=1, channelCount=channels, sampleRate=RATE, bitsPerSample=24)
    codes = np.random.default_rng(110).integers(-2**20, 2**20, (frames, channels))
    with openBw64(path, "w", forceBw64=True, formatInfo=fmt, chna=chna, axml=axml) as out:
        out.write(codes / (2**23 - 1))
    return frames


def reference(path, system):
    driver = OfflineRenderDriver(target_layout=system, speakers_file=None, output_gain_db=0.,
                                 fail_on_overload=True, enable_block_duration_fix=False)
    layout, _, _ = driver.load_output_layout()
    with openBw64Adm(path) as source:
        source.adm.validate()
        pcm = np.concatenate(list(driver.render_input_file(source, layout)))
    # EAR normalizes 24-bit PCM by 2^23 - 1. ooa normalizes by 2^23.
    return pcm * ((2**23 - 1) / 2**23), layout.channel_names


def verify_speakers(output, labels):
    roles = {"M+000": "centre", "LFE1": "lfe"}
    for pair, role in (("M{}030", "front"), ("M{}110", "surround"), ("M{}090", "side"), ("M{}135", "rear"),
                       ("U{}030", "top_front"), ("U{}045", "top_front"), ("U{}110", "top_rear"), ("U{}135", "top_rear")):
        roles[pair.format("+")] = f"{role}_left"
        roles[pair.format("-")] = f"{role}_right"
    with output.with_suffix(".wav.jsonl").open(encoding="utf-8") as sidecar:
        segment = next(row for row in map(json.loads, sidecar) if row["type"] == "segment")
    np.testing.assert_equal([speaker["name"] for speaker in segment["speakers"]], [roles[name] for name in labels])


def run(ooa, folder):
    for case in (*MATRICES, *CLOCKS):
        source = folder / f"{case}.wav"
        frames = write_bw64(source, case)
        sha256 = hashlib.sha256(source.read_bytes()).hexdigest()
        result = {"case": case, "frames": frames, "sha256": sha256, "max_abs": {}}
        for target, system in TARGETS.items():
            output = folder / f"{case}-{target}.wav"
            subprocess.run([ooa, "render", source, "--adm-cartesian", "direct",
                            "--target", target, "--output", output], check=True)
            expected, labels = reference(source, system)
            verify_speakers(output, labels)
            rate, actual = wavfile.read(output)
            if rate != RATE or len(actual) != frames:
                raise ValueError(f"{output}: {rate} Hz, {len(actual)} frames")
            np.testing.assert_allclose(actual, expected, atol=3e-8, rtol=0., equal_nan=False, err_msg=str(output))
            result["max_abs"][target] = float(np.max(np.abs(actual - expected)))
        print(json.dumps(result), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ooa", required=True, type=Path)
    parser.add_argument("--output", type=Path, help="new directory for inputs, renders and sidecars")
    args = parser.parse_args()
    if args.output:
        args.output.mkdir(parents=True)
        run(args.ooa, args.output)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            run(args.ooa, Path(tmp))

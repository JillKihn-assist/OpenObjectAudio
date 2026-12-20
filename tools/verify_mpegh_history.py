#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare native MPEG-H history, FFmpeg USAC and direct sine-window synthesis."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from verify_mpegh_signal import align_usac, bits, usac
from fixtures.mpegh_fd import compare, reference
from fixtures.mpegh_history import BOUNDARIES, HISTORY
from mpegh_mp4 import CFG, SYNC, packet


def project(au, left, right, end, common_ltpf=None):
    # Offsets belong to the authored AUs. Keep window, stereo, TNS,
    # scale factor, arithmetic reset, spectrum, sign and FAC bits.
    data = bits(au)
    common = data[4] == '1'
    ltpf = left - 1 if common_ltpf is None else common_ltpf
    shared = data[:ltpf] + data[ltpf + 1:left]
    for gain, stop in ((left, right), (right, end)):
        # With separate windows, each ICS follows its global gain.
        offset = gain + 8
        ics = 5 if common else offset
        short = data[ics:ics + 2] == '10'
        if not common:
            offset += 14 if short else 9
        # Skip LTPF, FDP and alias flags. A dependent short channel
        # omits FDP and inherits the previous alias bit.
        flags = 2 if data[0] == '0' and short else 3
        shared += data[gain:offset] + data[offset + flags:stop]
    # Without decoding sign bits, the final FAC flag bounds the last code.
    return align_usac(shared, len(shared) - 1)


def verify_sequence(args, directory, name, frames, boundaries, expected):
    shared = [project(au, *boundaries[i]) for i, au in enumerate(frames)]
    source = directory / f'{name}.mhas'
    source.write_bytes(SYNC + CFG + b''.join(packet(2, au) for au in frames))
    projection = directory / f'{name}.usac.m4a'
    projection.write_bytes(usac(shared))
    target = directory / f'{name}.f32le'
    subprocess.check_output([args.streams, 'decode', 'mpegh-fd', source, target])
    native = target.read_bytes()
    # The MP4 fixture has an edit that would omit the independent seed.
    external = subprocess.check_output([args.ffmpeg, '-v', 'error', '-xerror', '-ignore_editlist', '1',
                                        '-i', projection, '-map', '0:1', '-f', 'f32le', 'pipe:1'])
    return {'access_units': len(frames), 'samples_per_channel': len(expected),
            'native_vs_cosine': compare(native, expected),
            'usac_vs_cosine': compare(external, expected),
            'native_vs_usac': compare(native, list(struct.iter_unpack('<ff', external)))}


def verify(args, directory):
    frames = [bytes.fromhex(code) for code, _ in HISTORY]
    expected = reference([pair for _, pair in HISTORY])
    return verify_sequence(args, directory, 'history', frames, BOUNDARIES, expected)


def main(description, run):
    parser = argparse.ArgumentParser(description=description)
    parser.add_argument('--streams', default='ooa_streams')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--output', type=Path, help='keep fixtures in a new directory')
    args = parser.parse_args()
    if args.output:
        args.output.mkdir()
        report = run(args, args.output)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            report = run(args, Path(tmp))
    print(json.dumps(report))


if __name__ == '__main__':
    main(__doc__, verify)

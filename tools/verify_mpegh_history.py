#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Compare native MPEG-H history, FFmpeg USAC and direct sine-window synthesis."""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from verify_mpegh_signal import align, bits, usac
from fixtures.mpegh_fd import compare, reference
from fixtures.mpegh_history import BOUNDARIES, HISTORY
from mpegh_mp4 import CFG, SYNC, packet


def project(au, left, right, end):
    # Offsets belong to the authored AUs. Keep the independence, M/S,
    # scale factors, arithmetic resets, spectra, signs and FAC fields.
    # Omit common_ltpf and the three MPEG-H flags after each global gain.
    data = bits(au)
    return align(data[:left-1] + data[left:left+8] + data[left+11:right]
                 + data[right:right+8] + data[right+11:end])


def verify(args, directory):
    frames = [bytes.fromhex(code) for code, _ in HISTORY]
    shared = [project(au, *BOUNDARIES[i]) for i, au in enumerate(frames)]
    source = directory / 'history.mhas'
    source.write_bytes(SYNC + CFG + b''.join(packet(2, au) for au in frames))
    projection = directory / 'history.usac.m4a'
    projection.write_bytes(usac(shared))
    target = directory / 'history.f32le'
    subprocess.check_output([args.streams, 'decode', 'mpegh-fd', source, target])
    native = target.read_bytes()
    # The MP4 fixture has an edit that would omit the independent seed.
    external = subprocess.check_output([args.ffmpeg, '-v', 'error', '-xerror', '-ignore_editlist', '1',
                                        '-i', projection, '-map', '0:1', '-f', 'f32le', 'pipe:1'])
    expected = reference([pair for _, pair in HISTORY])
    return {'access_units': len(frames), 'samples_per_channel': len(expected),
            'native_vs_cosine': compare(native, expected),
            'usac_vs_cosine': compare(external, expected),
            'native_vs_usac': compare(native, list(struct.iter_unpack('<ff', external)))}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--streams', default='ooa_streams')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--output', type=Path, help='keep fixtures in a new directory')
    args = parser.parse_args()
    if args.output:
        args.output.mkdir()
        report = verify(args, args.output)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            report = verify(args, Path(tmp))
    print(json.dumps(report))

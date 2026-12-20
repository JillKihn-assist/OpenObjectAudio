#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Native DTS-HD PCM and optional file seeks against pre-encode masters.

Generate the vectors with tests/fixtures/dts_reference.rs and the pinned
harlettizer encoder. See docs/formats/dts-independent.md.
"""

import argparse
from collections import Counter
from dataclasses import replace
from hashlib import sha256
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from cli_tests import wav_payload
from dts_express_container import movie
from dts_ma_container import HEIGHTS, MA, track
from dts_mp4_cli import clip
from dts_mp4_fixture import pcm_track
from dts_reference import WAV_51, WAV_71, WAV_714
from streams_oracle import worker


# The master stores rear before side. Both native outputs use the opposite order.
BED = ('FL', 'FR', 'FC', 'LFE', 'Lss', 'Rss', 'Lsr', 'Rsr')
OUTPUT = {6: WAV_51, 8: BED, 12: BED + WAV_714[8:]}
NAMES = {
    'FL': 'front_left', 'FR': 'front_right', 'FC': 'centre', 'LFE': 'lfe',
    'Ls': 'surround_left', 'Rs': 'surround_right', 'Lss': 'side_left', 'Rss': 'side_right',
    'Lsr': 'rear_left', 'Rsr': 'rear_right', 'TFL': 'top_front_left', 'TFR': 'top_front_right',
    'TBL': 'top_rear_left', 'TBR': 'top_rear_right',
}


def cases():
    for layout, roles in [('51', WAV_51), ('71', WAV_71)]:
        for bits in (16, 24):
            master = f'ma_{layout}_{bits}'
            yield master, master, roles, 24
    yield 'ma_71_24_smooth', 'ma_71_24', WAV_71, 24
    for name in ('x_714_24', 'x_714_24_smooth'):
        yield name, 'x_714_24', WAV_714, 24
        yield name, 'x_714_24_fold71', WAV_71, 24
    for power in range(1, 9):
        yield f'x_segments_{1 << power}', 'x_heights', WAV_714, 8


def reference(source, roles, units):
    channels = len(roles)
    if len(source) != units * 512 * channels * 4:
        raise ValueError('unexpected length of the pre-encode master')
    order = [roles.index(role) for role in OUTPUT[channels]]
    sample = struct.Struct(f'<{channels}f')
    return b''.join(sample.pack(*(row[i] / (1 << 31) for i in order))
                    for row in struct.iter_unpack(f'<{channels}i', source))


def compare(label, pcm, expected, channels):
    if len(pcm) != len(expected):
        raise AssertionError(f'{label}: got {len(pcm)} bytes, expected {len(expected)}')
    if pcm != expected:
        offset = next(i for i, (a, b) in enumerate(zip(pcm, expected)) if a != b)
        frame, ch = divmod(offset // 4, channels)
        raise AssertionError(f'{label}: PCM differs at output frame {frame}, {OUTPUT[channels][ch]}')
    return len(pcm) // 4


def seek(cli, root, path, expected, channels, *, edited=False):
    profile = HEIGHTS if channels == 12 else MA
    layout = {6: '5.1', 8: '7.1', 12: '7.1.4'}[channels]
    frames = len(expected) // (channels * 4)
    boundary = frames // 2
    options = []
    if edited:
        # The physical ExSS bed has eight channels, including for 7.1.4.
        # Starts are in the 90 kHz media clock. Lengths use the 48 kHz movie clock.
        windows = [(152, 5048), (6432, frames - 17)]
        edits = tuple((a * 15 // 8, b - a) for a, b in windows)
        audio = replace(track(path, 48000, 8), clock=90000, ticks=960, edits=edits)
        path = root / 'edited.mp4'
        path.write_bytes(movie(pcm_track(), audio, movie_clock=48000, fragmented=True, fragment_size=3)[0])
        options = ['--stream', '1']
        expected = b''.join(clip(expected, a, b, channels) for a, b in windows)
        boundary = windows[0][1] - windows[0][0]
    length = len(expected) // (channels * 4)
    cuts = [(length - 525, 525), (boundary - 19, 1045), (0, 517), (boundary - 19, 1045)]
    schedule = root / 'ranges.txt'
    schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
    out = root / 'seek.wav'
    subprocess.run([cli, 'render', path, profile, '--target', layout, *options, '--ranges', schedule,
                    '--interval', '512', '-o', out, '--overwrite'], check=True, stdout=subprocess.DEVNULL)
    report = [json.loads(line) for line in (root / 'seek.wav.jsonl').read_text(encoding='utf-8').splitlines()]
    header, segment = report[:2]
    reads = [row for row in report if row['type'] == 'range']
    wave = out.read_bytes()
    if struct.unpack_from('<HI', wave, wave.index(b'fmt ') + 10) != (channels, 48000):
        raise AssertionError(f'{path.name} {layout}: unexpected WAVE format')
    if (header['codec'] != profile[2:].replace('-', '_') + '_v1'
            or (header['sample_rate'], header['decoded_samples'], header['edited_samples']) != (48000, frames, length)
            or [s['name'] for s in segment['speakers']] != [NAMES[r] for r in OUTPUT[channels]]
            or segment['delay_samples'] or [(r['start'], r['count']) for r in reads] != cuts
            or not reads[0]['checkpoint_frame']):
        raise AssertionError(f'{path.name} {layout}: unexpected seek report {report}')
    selected = b''.join(clip(expected, a, a + n, channels) for a, n in cuts)
    return compare(f'{path.name} {layout}', wav_payload(out), selected, channels)


def verify(streams, directory, cli, root):
    totals = Counter()
    for name, master, roles, units in cases():
        path = directory / f'{name}.dts'
        data = path.read_bytes()
        source = (directory / f'{master}.s32le').read_bytes()
        expected = reference(source, roles, units)
        channels = len(roles)
        mode = 'dts-fixed-heights' if channels == 12 else 'dts-xll-core'
        profile = 'native_fixed_heights' if channels == 12 else 'native_xll_core'
        label = f'{name} {mode}'
        counts = Counter()
        timing = {}
        if name.endswith('_smooth') or name.startswith('x_segments_'):
            lines = subprocess.check_output([streams, 'inspect', 'dts', path]).splitlines()
            assets = [json.loads(row)['assets'][0] for row in lines]
            if len(assets) != units:
                raise AssertionError(f'{label}: expected {units} physical access units')
        if name.startswith('x_segments_'):
            # All eight variants encode the same master. Verify both the
            # partition count and LSB coding to distinguish their coverage.
            segments = int(name.removeprefix('x_segments_'))
            timing.update(xll_segments=segments, xll_scalable_lsb=bool((segments.bit_length() - 1) % 2))
            if any(asset.get(k) != v for asset in assets for k, v in timing.items()):
                raise AssertionError(f'{label}: unexpected XLL segmentation or LSB coding')
        if name.endswith('_smooth'):
            # Prefetch must span multiple physical AUs, including continuations.
            timing['max_delay_aus'] = max(a.get('xll_delay_frames', 0) for a in assets)
            timing['continuations'] = sum('xll_sync_offset' not in a for a in assets)
            if timing['max_delay_aus'] < 2 or not timing['continuations']:
                raise AssertionError(f'{label}: missing cross-AU XLL prefetch')
        for skip in (0, units // 2):
            pcm, info = worker(streams, mode, data, 'decode', options=('--preroll', str(skip)))
            n = units - skip
            fields = dict(format='f32le', backend_profile=profile, sample_rate=48000, channels=channels,
                          access_units=n, frames=n * 512, height_units=n if channels == 12 else 0,
                          fallback_units=0, speakers=list(OUTPUT[channels]))
            if any(info.get(k) != v for k, v in fields.items()) or info.get('preroll_units', 0) != skip:
                raise AssertionError(f'{label}: unexpected output {info}')
            suffix = clip(expected, skip * 512, units * 512, channels)
            counts['preroll' if skip else 'full'] = compare(label, pcm, suffix, channels)
        if cli:
            counts['raw_seek'] = seek(cli, root, path, expected, channels)
            if name.endswith('_smooth'):
                counts['mp4_seek'] = seek(cli, root, path, expected, channels, edited=True)
        totals.update(counts)
        print(json.dumps(dict(stream=name, profile=profile, master=master, input_sha256=sha256(data).hexdigest(),
                              master_sha256=sha256(source).hexdigest(), speakers=OUTPUT[channels],
                              access_units=units, exact_samples=counts, **timing)))
    print(json.dumps(dict(total_exact_samples=totals)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('vectors', type=Path)
    parser.add_argument('--cli', type=Path, help='also verify file seeks with a full ooa build')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        verify(args.streams.resolve(), args.vectors, args.cli.resolve() if args.cli else None, Path(tmp))

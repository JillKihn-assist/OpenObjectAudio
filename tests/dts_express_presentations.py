# SPDX-License-Identifier: Apache-2.0
"""Exercise independent DTS Express presentations in one extension substream."""
import argparse
from binascii import crc_hqx
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from dts_express import content, embedded_unit, run, subwoofer, tonal, wrap
from fixtures.dts_lbr_residual import chunk, le


def multiplex(units, *, masks=(2, 1), order=(1, 0), clock=2):
    """Repack independent AUs. Masks address logical IDs, order controls storage."""
    # ETSI TS 102 114 Table 7-2. All presentations activate ExSS 0.
    bodies = [units[i][36:] for i in order]
    size = 32 + 20 * len(order)
    fields = [(32, 0x64582025), (11, 0), (8, size - 1), (16, size - 1 + sum(map(len, bodies))),
              (1, 1), (2, clock), (3, 7), (1, 0), (3, len(masks) - 1), (3, len(order) - 1),
              (len(masks), (1 << len(masks)) - 1)]
    fields.extend((8, mask) for mask in masks)
    fields.append((1, 0))
    fields.extend((16, len(body) - 1) for body in bodies)
    bits = ''.join(f'{value:0{width}b}' for width, value in fields)
    for i in order:
        # wrap() emits a 16-byte descriptor after the 90-bit single-presentation
        # prefix and 16-bit asset length. Keep its mapping and component fields.
        descriptor = ''.join(f'{b:08b}' for b in units[i][:36])[106:234]
        bits += descriptor[:9] + f'{i:03b}' + descriptor[12:]
    header = int(bits.ljust((size - 2) * 8, '0'), 2).to_bytes(size - 2, 'big')
    return header + struct.pack('>H', crc_hqx(header[5:], 0xffff)) + b''.join(bodies)


def decode(tool, stream, presentation=None, *, preroll=0, reject=False):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / 'input.dts'
        target = Path(directory) / 'output.f32le'
        source.write_bytes(stream)
        command = [tool, 'decode', 'dts-express', source, target]
        if presentation is not None:
            command += ['--presentation', str(presentation)]
        if preroll:
            command += ['--preroll', str(preroll)]
        result = subprocess.run(command, capture_output=True)
        if reject:
            assert result.returncode == 1 and not result.stdout and not target.exists(), result
            return
        assert result.returncode == 0, result.stderr
        return json.loads(result.stdout), target.read_bytes()


def inspect(tool, stream):
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / 'input.dts'
        source.write_bytes(stream)
        output = subprocess.check_output([tool, 'inspect', 'dts', source])
        return [json.loads(line) for line in output.splitlines()]


def programme_units():
    return wrap(tonal(2), groups=2), wrap(content())


def reordered(units):
    first = multiplex(units)
    return first, multiplex(units, order=(0, 1)), first


def write_fixtures(directory):
    directory.mkdir(parents=True, exist_ok=True)
    # The independent stereo asset encodes the same tones as the first
    # pair of the surround asset, using a different channel index width.
    stereo, surround = units = wrap(tonal(2), groups=2), embedded_unit()
    frames = reordered(units)
    (directory / 'express-pair.dts').write_bytes(b''.join(frames))
    (directory / 'express-surround.dts').write_bytes(surround * len(frames))
    (directory / 'express-stereo.dts').write_bytes(stereo * len(frames))


def check(tool):
    stereo, surround = units = programme_units()
    frames = reordered(units)
    first = frames[0]
    stream = b''.join(frames)
    for index, unit in enumerate((surround, stereo)):
        reference, pcm = run(tool, unit * 3)
        assert any(pcm)
        for preroll in (0, 1):
            report, selected = decode(tool, stream, index, preroll=preroll)
            for key in ('backend_profile', 'sample_rate', 'speakers', 'channels'):
                assert report[key] == reference[key], report
            assert report.get('preroll_units', 0) == preroll
            assert report['access_units'] == 3 - preroll and report['frames'] == 4096 * (3 - preroll)
            assert selected == pcm[preroll * 4096 * reference['channels'] * 4:], (index, preroll)
        assert decode(tool, unit * 3, 0)[1] == pcm

    decode(tool, first, reject=True)
    decode(tool, first, 2, reject=True)
    decode(tool, stereo, 1, reject=True)
    decode(tool, multiplex(units, masks=(0, 1)), 0, reject=True)
    decode(tool, multiplex(units, masks=(3, 1)), 0, reject=True)

    # Same format, audio and table slot. Only the selected logical ID changes.
    same = (stereo, stereo)
    switched = multiplex(same) + multiplex(same, masks=(1, 2), order=(0, 1))
    decode(tool, switched, 0, reject=True)
    decode(tool, switched, 0, preroll=1, reject=True)

    # Without the static directory only presentation 0 / asset 0 remains.
    tail = wrap(tonal(2), groups=2, init=0, static=False)
    decode(tool, multiplex(same, masks=(1, 2)) + tail, 1, reject=True)
    decode(tool, multiplex(same) + tail, 0, reject=True)
    assert decode(tool, stereo + tail, 0)[1] == run(tool, stereo * 2)[1]

    # Corrupt only the inner checksum domain, after one good AU has been decoded.
    damaged = bytearray(stereo)
    damaged[-1] ^= 1
    broken = first + multiplex((damaged, surround), order=(0, 1))
    decode(tool, broken, 1, reject=True)
    assert decode(tool, broken, 0)[1] == run(tool, surround * 2)[1]

    # The ExSS contains 4096 ticks. A 6144-sample, 48 kHz asset needs a
    # 32 kHz reference clock. Only the conflicting programme must fail.
    longer = wrap(tonal(2), groups=2, flags=4)
    conflict = multiplex((longer, surround))
    row, = inspect(tool, conflict)
    assert (row['exss_clock_hz'], row['exss_ticks']) == (48000, 4096)
    assert [a['lbr']['duration_matches_exss'] for a in row['assets']] == [True, False]
    decode(tool, conflict, 1, reject=True)
    assert decode(tool, conflict, 0)[1] == run(tool, surround)[1]

    # All eight programmes span the same duration at three PCM rates.
    variants = (wrap(tonal(1), groups=1, sample_code=0), wrap(tonal(2), groups=2, sample_code=1),
                longer, wrap(tonal(2), groups=2, flags=12))
    units = variants * 2
    masks = tuple(1 << i for i in reversed(range(8)))
    packet = multiplex(units, masks=masks, order=(4, 6, 7, 0, 2, 5, 3, 1), clock=0)
    for p in (0, 1, 2, 3, 7):
        assert decode(tool, packet * 2, p)[1] == run(tool, units[7 - p] * 2)[1]

    ecs = chunk(11, le(0, 7) + le(32, 7) + '0' * (5 * 32 * 4))
    embedded = wrap(ecs + subwoofer() + tonal(7), flags=0x34)
    rows = inspect(tool, first + multiplex((stereo, embedded), masks=(1, 2), order=(0, 1)))
    assert len(rows) == 2
    for row, masks, extra in zip(rows, ((2, 1), (1, 2)), (0, len(ecs) - 2)):
        assert [(p['index'], p['asset_mask']) for p in row['presentations']] == list(enumerate(masks))
        assets = {a['index']: a['lbr'] for a in row['assets']}
        for i, mask, size in ((0, 2, 0), (1, 15, extra)):
            lbr = assets[i]
            assert (lbr['header'], lbr['sample_rate'], lbr['speaker_mask'], lbr['ecs_bytes']) == (
                'init', 48000, mask, size), lbr


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('tool', nargs='?', help='ooa_streams executable')
    mode.add_argument('--write-fixtures', type=Path, metavar='DIR')
    args = parser.parse_args()
    if args.write_fixtures:
        write_fixtures(args.write_fixtures)
    else:
        check(args.tool)

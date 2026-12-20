# SPDX-License-Identifier: Apache-2.0
"""Offline FEFE reception, physical framing and cold XLL acquisition. See docs/TRANSPORT_API.md."""
import argparse
from collections import Counter
from fractions import Fraction
from hashlib import sha256
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from cli_tests import wave_planes
from dts_cli import source_pair
from dts_mp4_fixture import SYNC, mp4, pcm_track, track
from transport_uhd_receiver import build_scanner, scanner_records, stream
from verify_dts_transport import packets


def frames(scanner, chunks, lookahead, expected):
    # Preserve arrival boundaries. The second HAL instance sees neither
    # MBControl nor carrier offsets. It closes a frame at the next sync word.
    data = b''.join(struct.pack('<H', len(chunk)) + chunk for _, chunk in chunks + lookahead)
    found = list(scanner_records([scanner, 'stream-es'], data))
    if len(found) != expected:
        raise AssertionError(f'X88 returned {len(found)} of {expected} AUs')
    return found


def render(cli, root, units, rate, first, audible, totals):
    path, wav = root / 'received.dtsuhd', root / 'received.wav'
    path.write_bytes(b''.join(unit for _, unit in units))
    subprocess.run([cli, 'render', path, '--target', '5.1', '--output', wav, '--overwrite'],
                   stdout=subprocess.DEVNULL, check=True)
    planes = wave_planes(wav)
    rows = map(json.loads, wav.with_suffix('.wav.jsonl').read_text().splitlines())
    width = 512 * rate // 48000
    intervals = [(row['sample_rate'], row['start_sample'], row['sample_count'], row['uhd_pbr']['muted'])
                 for row in rows if row['type'] == 'frame']
    if intervals != [(rate, i * width, width, first + i < audible) for i in range(len(units))]:
        raise AssertionError('wrong acquisition time or sample clock')
    if [len(p) for p in planes] != [width * len(units)] * 6:
        raise AssertionError('wrong length for the received timeline')
    # XLL markers and delays from fixtures/dts_uhd_pbr.hpp. Only audio
    # available after cold acquisition is audible, at its original position.
    for i, sample in enumerate(zip(*planes), first * width):
        au = i // width
        expected = [0.] * 6
        if au >= audible:
            left = 4 if au % 2 else 0
            expected[left:left + 2] = source_pair(i)
        if not all(abs(x - y) <= 1e-6 for x, y in zip(sample, expected)):
            raise AssertionError(f'wrong received 5.1 sample at {i}: {sample} != {expected}')
    totals.update(pcm_frames=len(planes[0]), muted_frames=(audible - first) * width)


def check(args, root, scanner, wire, info, rate, timeline, totals):
    base, records = timeline
    byte_rate = 2 * info['carrier_channels'] * info['carrier_rate_hz']
    count = info['bursts_per_au']
    bursts = stream(scanner, wire)
    # Even for eight bursts the first two chunks together cover the
    # eight bytes of lookahead required by the HAL sync scanner.
    lookahead = bursts[:2]
    totals.update(configs=1, chunks=len(bursts))
    for first, audible in ((0, 3), (2, 4), (4, 5), (6, 6)):
        chunks = bursts
        packets_left = records[first:]
        if first:
            # Start a fresh IEC scan just before the final chunk of the
            # preceding predictive frame. Keep its absolute Pa position.
            orphan = first * count - 1
            start = bursts[orphan][0] - 30
            chunks = stream(scanner, wire[start:], start)
            if chunks != bursts[orphan:]:
                raise AssertionError('unexpected recovery from partial carrier')
            # The ES scanner measures sync-to-sync distances, but the first
            # marker and the next arrive in different calls. The first
            # marker position is local to a call, so the read cursor lags.
            shifted = frames(scanner, chunks, lookahead, len(packets_left))
            data = b''.join(chunk for _, chunk in chunks)
            cursor = 0
            for (offset, unit), record in zip(shifted, packets_left):
                n = int(record['size'])
                if ((offset, unit) != (cursor, data[cursor:cursor + n])
                        or 'SHA256:' + sha256(unit).hexdigest() == record['data_hash']):
                    raise AssertionError('unexpected orphan handling in the pinned HAL')
                cursor += n
            totals.update(orphan_shifted_aus=len(shifted), restarts=1)
            # Only the test host reads BurstIndex. These restart points
            # place a sync FTOC in the next complete sequence.
            index = next(i for i, (pa, _) in enumerate(chunks) if (wire[pa + 9] & 0x1c) == 0)
            chunks = chunks[index:]

        # Map the ES scanner's compressed-byte offsets back to the IEC
        # scanner's Pa positions, independently of the configured count.
        starts = {}
        cursor = 0
        for pa, data in chunks:
            starts[cursor] = pa
            cursor += len(data)
        starts[cursor] = len(wire)
        units = frames(scanner, chunks, lookahead, len(packets_left))
        for (at, unit), record in zip(units, packets_left):
            pa, end = starts[at], starts[at + len(unit)]
            actual = (Fraction(pa, byte_rate), Fraction(end - pa, byte_rate), len(unit),
                      unit.startswith(SYNC), 'SHA256:' + sha256(unit).hexdigest())
            expected = (base * record['pts'], base * record['duration'], int(record['size']),
                        'K' in record['flags'], record['data_hash'])
            if actual != expected:
                raise AssertionError(f'physical AU differs at Pa {pa}: {actual} != {expected}')
        totals['resumed_aus' if first else 'continuous_aus'] += len(units)
        render(args.cli, root, units, rate, first, audible, totals)


def verify(args, root):
    scanner = build_scanner(args.refs, root, args.cc)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, lanes, counts in (('objects-pbr', 2, (2, 4)), ('objects-192000-pbr', 8, (4, 8))):
        audio = track(root / f'{name}.dtsuhd', clock=96000)
        container = root / f'{name}.mp4'
        container.write_bytes(mp4(pcm_track(), audio, fragmented=lanes == 8, fragment_size=2)[0])
        timeline = packets(args.ffprobe, container)
        totals = Counter()
        for count in counts:
            dst = root / f'{name}-{count}.iec'
            info = json.loads(subprocess.check_output([
                args.tool, 'pack', 'dts-uhd', container, dst, '--coded-stream', '1',
                '--carrier-channels', str(lanes), '--bursts-per-au', str(count),
                '--delay-factor', '2', '--uhd-payload', 'fefe', '--chunk-frames', '257']))
            if (info['carrier_channels'], info['bursts_per_au']) != (lanes, count):
                raise AssertionError('unexpected carrier configuration')
            check(args, root, scanner, dst.read_bytes(), info, audio.rate, timeline, totals)
        stats[name] = totals
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--cli', type=Path, required=True, help='ooa with native DTS-UHD scene rendering')
    parser.add_argument('--refs', type=Path, required=True, help='directory containing aml_dtsx_dec_api.c')
    parser.add_argument('--cc', default='cc', help='C11 compiler')
    parser.add_argument('--ffprobe', default='ffprobe')
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

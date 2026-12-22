#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline IEC 61937 interop with the stock FFmpeg 9.1 spdif muxer and demuxer."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from dts_core_reference import core_frames
from fixtures.dts_embedded import split_core
from streams_cli import HERE as TESTS, swap
from streams_oracle import encode, exact, worker
from transport_cli import chain
from truehd_containers import access_units
from truehd_pcm import AU_FRAMES
from truehd_probe import SMPTE_TIMESTAMP
from truehd_render_clock import stream


def remux(ff, data, source, target, *options):
    return subprocess.check_output([*ff, '-f', source, '-i', 'pipe:0', '-c:a', 'copy',
                                    *options, '-f', target, 'pipe:1'], input=data)


def pack14(frame):
    # Each Core frame starts on a fresh, sign-extended 14-bit word.
    bits = ''.join(f'{byte:08b}' for byte in frame)
    return b''.join(int(bits[i] * 2 + bits[i:i+14].ljust(14, '0'), 2).to_bytes(2, 'big')
                    for i in range(0, len(bits), 14))


def round_trips(tool, ff, root):
    def check(label, codec, source, original, size, presentation=None):
        fmt = codec if presentation is None else 'dts-compatible'
        options = ['--chunk-frames', '257']
        if presentation is not None:
            options += ['--presentation', str(presentation)]
        wire = worker(tool, fmt, source, options=options)
        exact(label + ' carrier', wire, remux(ff, original, codec, 'spdif'), size)
        exact(label + ' payload', original, remux(ff, wire, 'spdif', codec), len(original))

    for rate in (32000, 44100, 48000):
        # AC-3 and E-AC-3 include 256 samples of encoder delay.
        for codec, kbps, period in (('ac3', 448, 6144), ('eac3', 640, 24576)):
            audio = encode(ff, codec, rate, 6, 13 * 1536 - 256, kbps)
            check(f'{codec} {rate} LE', codec, swap(audio), audio, 13 * period)

        audio = encode(ff, 'dts', rate, 2, 16 * 512, 768)
        packed = b''.join(map(pack14, core_frames(audio)))
        for name, data in (('BE16', audio), ('LE16', swap(audio)), ('BE14', packed), ('LE14', swap(packed))):
            check(f'DTS I {rate} {name}', 'dts', data, audio, 16 * 2048)

    # Encode one complete group so each repetition starts at convsync.
    for blocks, kbps in ((1, 6140), (2, 3072), (3, 1500)):
        group = encode(ff, 'eac3', 48000, 2, 1536 - 256, kbps)
        if (1, 2, 3, 6)[(group[4] >> 4) & 3] != blocks:
            raise AssertionError(f'unexpected E-AC-3 block count at {kbps} kbit/s')
        check(f'E-AC-3 {blocks} blocks/frame', 'eac3', (group + swap(group)) * 2, group * 4, 4 * 24576)
    joc = (TESTS / 'c_api_room.ec3').read_bytes()
    check('E-AC-3 JOC', 'eac3', (joc + swap(joc)) * 3, joc * 6, 6 * 24576)

    # Only OOA sees the ExSS directories. FFmpeg receives the selected Core.
    units = core_frames(encode(ff, 'dts', 48000, 2, 32 * 512, 768))
    low, high = units[:16], units[16:]
    both = b''.join(chain(a, b) for a, b in zip(low, high))
    for index, selected in enumerate((low, high), 1):
        check(f'DTS I programme {index}', 'dts', both, b''.join(selected), 16 * 2048, index)
    for kind, distance in (('II', 2), ('III', 4)):
        audio = (root / f'core-span-{distance * 512}.dts').read_bytes()
        source = b''.join(part for unit in core_frames(audio) for part in split_core(unit, distance, inherit=True))
        check(f'DTS {kind} split', 'dts', source, audio, 3 * distance * 2048, 0)


def variable_type_iv(tool, ff, root):
    # Each fixture holds three AUs. Switch period in both directions without
    # changing the 48 kHz base clock or the number of carrier channels.
    for fmt, lanes, ticks in (('dts-hd', 8, (512, 1024, 512)), ('dts-hd-2ch', 2, (2048, 1024, 512, 4096, 512))):
        source = b''.join((root / f'ma-ticks-{n}.dts').read_bytes() for n in ticks)
        wire = worker(tool, fmt, source, options=('--chunk-frames', '257'))
        reference = remux(ff, source, 'dts', 'spdif', '-dtshd_rate', str(48000 * 2 * lanes))
        exact(f'DTS IV {lanes} lanes', wire, reference, 3 * sum(ticks) * 4 * lanes * 2)


def mat_tails(tool, ff):
    def check(label, encoded, periods, ticks, tail):
        units = access_units(encoded)
        times = [int.from_bytes(unit[2:4], 'big') for unit in units]
        if len(units) != 24 * periods + 1 or any((b - a) % 65536 != ticks for a, b in zip(times, times[1:])):
            raise AssertionError(f'{label} unexpected TrueHD input clock')
        source = b''.join(units[:24 * (periods - 1) + tail])
        wire = worker(tool, 'truehd', source, options=('--chunk-frames', '257'))
        # FFmpeg only emits a pending period on further input. Give it the
        # first AU of the next period at its original FIFO timestamp. Nothing
        # from this extra AU belongs to the periods compared here.
        reference = remux(ff, source + units[-1], 'truehd', 'spdif')
        exact(f'{label} tail {tail}/24', wire, reference, periods * 61440)
        stamped = worker(tool, 'truehd', SMPTE_TIMESTAMP + source)
        exact(f'{label} SMPTE', stamped, reference, periods * 61440)

    # Cross a full 16-bit clock cycle before the final period. An odd period
    # count places the extra AU between FFmpeg's 16-AU major syncs.
    for rate, channels, tail in ((44100, 2, 1), (48000, 6, 12), (88200, 6, 13),
                                 (96000, 2, 23), (176400, 2, 24), (192000, 6, 1)):
        ticks = AU_FRAMES[rate]
        periods = (65536 // (ticks * 24) + 2) | 1
        audio = encode(ff, 'truehd', rate, channels, (24 * periods + 1) * ticks)
        check(f'TrueHD {rate} Hz {channels} ch', audio, periods, ticks, tail)
    check('TrueHD 4 substreams with OAMD', stream((24 * 210 + 1) * 40), 210, 40, 13)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    ffmpeg = [args.ffmpeg, '-nostdin', '-v', 'error', '-xerror']
    print(subprocess.check_output([args.ffmpeg, '-version'], text=True).splitlines()[0])
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([args.fixture.resolve(), tmp], check=True)
        round_trips(args.tool.resolve(), ffmpeg, Path(tmp))
        variable_type_iv(args.tool.resolve(), ffmpeg, Path(tmp))
    mat_tails(args.tool.resolve(), ffmpeg)

#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check MPEG-H packet locations and timing, then decode the shared USAC spectrum only."""
import argparse
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tests'))
from coded_mp4_fixture import full
from fixtures.mpegh_fd import align, bits
from mpegh_mp4 import CFG, ROLL_CONFIG, ROLL_MHAC, SYNC, packet, wrap


RATE = 48000
N = 1024
# One positive unit before applying the sign bit. Each reset spectrum has
# 16 pairs, with symbol 1 at pair 10 (left) or symbol 4 at pair 15 (right).
SPECTRA = ('1111110001011', '111111101100')
BINS = (20, 31)
PREROLL = (-176, 180)
TRIM_START, TRIM_END = 96, 304


def align_usac(data, arithmetic_end):
    # FFmpeg 9.1 rewinds 14 bits after arithmetic decoding, but its checked
    # reader advances at most 8 bits past the packet. Supply the remaining
    # lookahead to the USAC comparison only, leaving the MPEG-H AU intact.
    payload = align(data)
    if arithmetic_end + 14 > len(payload) * 8 + 8:
        payload += b'\0'
    return payload


def frame(gains, extension=''):
    # Independent, FD/FD, no TNS, common long sine window, eight common
    # scalefactor bands, no M/S. MPEG-H also signals common_ltpf = 0.
    data = '1' + extension + '0001' + '000' + '001000' + '100' + '0'
    for gain, code in zip(gains, SPECTRA):
        data += f'{abs(gain):08b}'
        data += '000'  # LTPF absent, previous/current alias symmetry zero.
        data += '0' * 7 + code + str(int(gain > 0)) + '0'  # Zero deltas, sign, no FAC.
    return align(data)


def preroll(config):
    prev = frame(PREROLL, '0')
    # No crossfade, one embedded AU. The config is in-band for MHAS.
    body = f'{len(config):04b}' + bits(config) + '0001' + f'{len(prev):016b}' + bits(prev)
    return '10' + f'{len(body) // 8:08b}' + body


def project_usac(payload, cpe):
    """Remove MPEG-H-only fields from the generated fixed-width CPE."""
    # Retain independence, core modes, window and stereo info. Skip common_ltpf.
    shared = payload[0] + payload[cpe:cpe + 16]
    pos = cpe + 17
    for code in SPECTRA:
        # Keep global gain and every bit after the three LTPF/alias flags,
        # through FAC. The second channel has a shorter arithmetic code.
        end = pos + 8 + 3 + 7 + len(code) + 2
        shared += payload[pos:pos + 8] + payload[pos + 11:end]
        pos = end
    return align(shared)


def check_stream(tool, path, gains, kind):
    raw = kind == 'mhas'
    bare = kind == 'mha1'
    config = ROLL_CONFIG if bare else b''
    sync = [True] + [False] * (len(gains) - 1)
    frames, samples, intervals = [], [], []
    for i, gain in enumerate(gains):
        ext = '' if raw else (preroll(config) if i == 0 else '0')
        coded = frame(gain, ext)
        frames.append(coded)
        start = TRIM_START if not bare and i == 0 else 0
        end = TRIM_END if not bare and i == len(gains) - 1 else 0
        intervals.append((start, N - start - end))
        if bare:
            samples.append(coded)
        else:
            header = SYNC + (CFG if raw else packet(1, ROLL_CONFIG)) if i == 0 else b''
            if start or end:
                header += packet(17, struct.pack('>H', 0xa000 + start if start else 0x8000 + end))
            samples.append(header + packet(2, coded))
    args = [tool, 'inspect', 'mpegh', path]
    if raw:
        data = b''.join(samples)
    else:
        data, _ = wrap(*samples, codec=kind.encode(), boxes=ROLL_MHAC if bare else b'',
                       ticks=[n for _, n in intervals], sync=sync)
        args += ['--coded-stream', '1']
    path.write_bytes(data)
    rows = [json.loads(line) for line in subprocess.check_output(args).splitlines()]
    events = [r for r in rows if bare or r['type'] == 2]
    if len(events) != len(frames):
        raise ValueError(f'{kind}: got {len(events)} frames, expected {len(frames)}')
    elapsed, projected = 0, []
    for i, (event, coded, (start, count)) in enumerate(zip(events, frames, intervals)):
        pos = event['offset'] if raw else event['mp4_offset' if bare else 'packet_file_offset']
        header = event.get('header_bytes', 0)
        actual = data[pos + header:pos + event['bytes']]
        if actual != coded:
            raise ValueError(f'{kind}: AU {i} payload differs at offset {pos}')
        payload = bits(actual)
        cpe = 1 if raw else 2  # Independence plus optional extension presence.
        t = event['timing']
        if (t['sample_rate'], t['frame_samples'], t['first_sample'], t['samples']) != (RATE, N, start, count):
            raise ValueError(f'{kind}: AU {i} interval differs: {t}')
        if not raw:
            clock = event['timescale'], event['decode_time'], event['duration'], event['clock_delta_ticks']
            if clock != (RATE, elapsed, count, 0):
                raise ValueError(f'{kind}: AU {i} clock differs: {clock}')
            if i == 0:
                roll = event['preroll']
                inner, = roll['frames']
                offset = roll['config_bit_offset']
                if payload[offset:offset + 8 * roll['config_bytes']] != bits(config):
                    raise ValueError(f'{kind}: wrong preroll configuration')
                cpe = inner['bit_offset'] + 8 * inner['bytes']
                previous = payload[inner['bit_offset']:cpe]
                if previous != bits(frame(PREROLL, '0')):
                    raise ValueError(f'{kind}: wrong preroll frame')
                projected.append(project_usac(previous, 2))
        projected.append(project_usac(payload, cpe))
        elapsed += count
    return elapsed, projected


def usac(frames):
    # AAC AudioSpecificConfig, AOT 42 USAC, 48 kHz, 1024, one stereo CPE.
    asc = bytes.fromhex('f94643220400')
    decoder = b'\x04\x15\x40\x15' + bytes(11) + b'\x05\x06' + asc
    esds = full(b'esds', b'\x03\x1d\0\x01\0' + decoder + b'\x06\x01\x02')
    return wrap(*frames, codec=b'mp4a', boxes=esds, channels=2)[0]


def check_pcm(ffmpeg, path, gains, frames):
    # Decode the preceding AU as an ordinary USAC frame to measure its overlap.
    # The MP4 fixture's edit list would otherwise omit the first AU.
    path.write_bytes(usac(frames))
    pcm = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-ignore_editlist', '1',
                                   '-i', path, '-map', '0:1', '-f', 'f32le', 'pipe:1'])
    if len(pcm) != len(gains) * N * 8:
        raise ValueError(f'Unexpected USAC PCM length: {len(pcm)} bytes')
    errors = []
    for ch, k in enumerate(BINS):
        # Direct IMDCT of a single signed unit coefficient and sine window.
        basis = [math.cos(math.pi / N * (n + 0.5 + N / 2) * (k + 0.5))
                 * math.sin(math.pi / (2 * N) * (n + 0.5)) for n in range(2 * N)]
        previous = peak = 0.0
        for i, pair in enumerate(gains):
            gain = pair[ch]
            scale = math.copysign(2 ** ((abs(gain) - 100) / 4) / (32768 * N), gain)
            for n in range(N):
                actual = struct.unpack_from('<f', pcm, 8 * (i * N + n) + 4 * ch)[0]
                expected = scale * basis[n] + previous * basis[n + N]
                error = abs(actual - expected)
                if not error <= 1e-6:
                    raise ValueError(f'USAC channel {ch}, AU {i}, sample {n}: {actual} vs {expected}')
                peak = max(peak, error)
            previous = scale
        errors.append(peak)
    return errors


def verify(args, directory):
    gains = [g for g in [(188, 184), (-184, 180), (184, -184)] for _ in range(args.hold)]
    clocks, cores = {}, {}
    for kind in ('mhas', 'mhm1', 'mha1'):
        path = directory / ('tones.mhas' if kind == 'mhas' else f'tones.{kind}.mp4')
        clocks[kind], cores[kind] = check_stream(args.streams, path, gains, kind)
    if cores['mhm1'] != cores['mha1'] or cores['mhm1'][1:] != cores['mhas']:
        raise ValueError('Projected USAC frame mismatch across carriers')
    errors = check_pcm(args.ffmpeg, directory / 'reference.usac.m4a', [PREROLL, *gains], cores['mhm1'])
    print(json.dumps({'mpegh_inspected_aus_per_stream': len(gains), 'mpegh_timing_samples': clocks,
                      'usac_pcm_frames_per_channel': N * (1 + len(gains)), 'usac_max_abs_error': errors}))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--streams', default='ooa_streams')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--hold', type=int, default=4, help='access units per gain and sign setting')
    parser.add_argument('--output', type=Path, help='keep fixtures in a new directory')
    args = parser.parse_args()
    if args.hold < 1:
        parser.error('--hold must be positive')
    if args.output:
        args.output.mkdir()
        verify(args, args.output)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            verify(args, Path(tmp))

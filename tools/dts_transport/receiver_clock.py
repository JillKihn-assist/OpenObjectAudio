#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline Type IV receiver timing. See docs/formats/dts-transport-reference.md."""
import argparse
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
from io import BytesIO
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tests'))
from transport_uhd_receiver import PINS, cases, mp4, packets, pcm_track
from transport_mediainfo import MediaInfoReader
from dts_express_container import movie
from dts_mp4_fixture import PREDICTIVE, SYNC, track


def build(args, root):
    source = args.iec.read_bytes()
    if sha256(source).hexdigest() != PINS['iec.rs']:
        raise ValueError(f"expected iec.rs SHA-256 {PINS['iec.rs']}")
    (root / 'iec.rs').write_bytes(source)
    (root / 'clock.rs').write_bytes(Path(__file__).with_suffix('.rs').read_bytes())
    subprocess.run(['rustc', '--edition=2024', 'clock.rs'], cwd=root, check=True)
    return root / 'clock'


def build_sync(refs, root):
    # This probe calls protected C++ methods. Use the matching headers and binary.
    lib = refs / 'MediaInfoLib/libmediainfo.0.dylib'
    if sha256(lib.read_bytes()).hexdigest() != '45b56602ba8e4bd58341d8cfe36e22411fe78834cbca748080b3fb378a5c3081':
        raise ValueError('expected the MediaArea 26.12 universal macOS library')
    src = refs / 'MediaInfoLib/Source'
    subprocess.run(['c++', '-std=c++20', '-DUNICODE', '-D_UNICODE', '-I', src,
                    '-I', src / 'ThirdParty/aes-gladman', '-I', refs / 'ZenLib/Source',
                    Path(__file__).with_name('mediainfo_sync.cpp'), lib, '-o', root / 'sync'], check=True)
    return MediaInfoReader(lib)


def signals(root):
    for name, audio, clock, _ in cases(root):
        if audio.fourcc == b'dtse':
            yield name, audio, clock, [(2, 1, 0)]
        elif audio.fourcc == b'dtsx':
            # 192 alternating sync and predictive AUs cross the raw demuxer's 4096-byte reads.
            modes = [(2, 2, 1), (2, 8, 4), (8, 4, 2), (8, 8, 8)]
            yield name, replace(audio, samples=audio.samples * 12), clock, modes
        elif name in ('44100', '88200', '176400'):
            lanes = 8 if audio.rate > 96000 else 2
            yield name, replace(audio, samples=audio.samples * 4), clock, [(lanes, 4, 2)]
    for name, modes in [('objects', [(2, 2, 1), (2, 4, 2)]),
                        ('objects-192000', [(8, 4, 4), (8, 8, 8)])]:
        plain = track(root / f'{name}-pbr-reference.dtsuhd', clock=96000)
        yield name, plain, 48000, modes
        pbr = track(root / f'{name}-pbr.dtsuhd', clock=96000)
        # Insert both sync patterns in a discarded XLL tail after fixing the MP4 boundaries.
        first = pbr.samples[0][:-8] + SYNC + PREDICTIVE
        yield name + '-pbr', replace(pbr, samples=(first, *pbr.samples[1:])), 48000, modes


def interrupt(wire, period, count, width):
    # Two late writes between AUs. The receiver learns the period from the wire.
    first = 2 * count * period
    second = 4 * count * period
    pause = 2 * period + 1
    header = (8 + width - 1) // width
    events = [('Late', first + 1, 1), ('Data', first + 1 + header, 1),
              ('Late', second + 2, 2), ('Overdue', second + 2 + period, period + 2),
              ('Data', second + 1 + pause + header, 1 + pause)]
    a, b = first * width, second * width
    return wire[:a] + bytes(width) + wire[a:b] + bytes(pause * width) + wire[b:], events


def listen(receiver, wire, lanes, rate):
    result = subprocess.run([receiver, str(lanes), str(rate)], input=wire, capture_output=True, check=True)
    marks = [(kind, int(frame), int(held)) for kind, frame, held in
             (line.split() for line in result.stderr.decode().splitlines())]
    return marks, BytesIO(result.stdout)


def timed_bursts(receiver, wire, lanes, rate, events, totals):
    marks, data = listen(receiver, wire, lanes, rate)
    width = 2 * lanes
    pause = events[-1][-1] if events else 0
    if marks != [*events, ('End', len(wire) // width, pause)]:
        raise AssertionError(f'unexpected receiver timing {marks}')
    totals.update(kind.lower() for kind, _, _ in marks if kind != 'End')

    # The sniffer emits one mark per frame. Overdue can mask Data when both
    # fall in the frame containing Pd. Match either mark to an actual Pa.
    header = (8 + width - 1) // width
    resumes = {(frame - header) * width: taken for kind, frame, taken in marks if kind in ('Data', 'Overdue')}
    held = 0
    while record := data.read(10):
        at, n = struct.unpack('<QH', record)
        held = resumes.get(at, held)
        yield at, held, data.read(n + n % 2)[:n]
    if held != marks[-1][2]:
        raise AssertionError('unaccounted pause at end of transmission')


def receive(receiver, wire, lanes, rate, period, mapping, events, totals):
    width = 2 * lanes
    es = bytearray()
    starts = {}
    held = 0
    for at, held, body in timed_bursts(receiver, wire, lanes, rate, events, totals):
        i = len(starts)
        if at != width * (i * period + held):
            raise AssertionError(f'unexpected Pa at {at} for burst {i}')
        starts[len(es)] = Fraction(at - held * width, width * rate)
        # Strip the wrapper only. No MBControl inspection or AU reassembly.
        if mapping == 'lbr':
            es.extend(body[12:12 + int.from_bytes(body[10:12], 'big')])
        else:
            es.extend(body[1:] if mapping == 'raw' else body[12:])
    starts[len(es)] = Fraction(len(wire) - held * width, width * rate)
    return es, starts


def timestamps(base, rows):
    return [(base * p['pts'], base * p['duration'], int(p['size']), 'K' in p['flags'], p['data_hash'])
            for p in rows]


def raw_timeline(probe, path, es, rate):
    path.write_bytes(es)
    report = json.loads(subprocess.check_output([
        probe, '-v', 'error', '-f', 'dtsuhd', '-show_entries',
        'packet=pts,duration,size,flags,data_hash:stream=time_base,sample_rate',
        '-show_data_hash', 'sha256', '-of', 'json', path]))
    stream, = report['streams']
    if int(stream['sample_rate']) != rate:
        raise AssertionError(f'unexpected raw sample rate {stream}')
    return timestamps(Fraction(stream['time_base']), report['packets'])


def check_sync(reader, root, refs, es, starts, rate, expected, totals):
    # Compare the unmodified synchronization stage and the complete reader
    # on the same bytes. Only the former supplies physical offsets here.
    data = bytes(es)
    output = subprocess.check_output([root / 'sync'], input=data,
                                     env=dict(os.environ, DYLD_LIBRARY_PATH=str(refs / 'MediaInfoLib')))
    logical = {}
    pts = Fraction(0)
    for line, packet in zip(output.splitlines(), expected, strict=True):
        at, size, extent, sync, ticks, clock, hz = map(int, line.split())
        duration = Fraction(ticks, clock)
        digest = 'SHA256:' + sha256(data[at:at + size]).hexdigest()
        if (pts, duration, size, bool(sync), digest) != packet or hz != rate:
            raise AssertionError(f'MediaInfo synchronization differs from MP4 at {at}')
        if (starts[at], starts[at + size]) != (pts, pts + duration):
            raise AssertionError(f'MediaInfo FTOC clock differs from carrier at {at}')
        logical[at] = extent
        totals.update(sync_aus=1, sync_predictive=1 - sync)
        pts += duration

    # Use the same repeat for lookahead on both paths. Count only the original stream.
    frames = [f for f in reader.frames([(0, data)], data) if int(f.get('offset')) < len(data)]
    if not frames:
        raise AssertionError('no MediaTrace blocks in the original stream')
    for frame in frames:
        at, size = int(frame.get('offset')), int(frame.get('size'))
        if logical[at] != size:
            raise AssertionError(f'MediaTrace size differs from the FTOC result at {at}')
    totals.update(mediainfo_blocks=len(frames))


def check(args, root, receiver, reader, label, mapping, audio, modes, clock, totals):
    lbr = mapping == 'lbr'
    container = root / 'source.mp4'
    container.write_bytes((movie if lbr else mp4)(pcm_track(), audio, fragmented=audio.rate > 48000,
                                                  fragment_size=2)[0])
    expected = timestamps(*packets(args.ffprobe, container))
    if lbr:
        source = root / 'source.es'
        source.write_bytes(b''.join(audio.samples))
    else:
        source = container
    for lanes, count, delay in modes:
        out = root / f'{label}-{mapping}-{lanes}-{count}.iec'
        options = [] if lbr else ['--coded-stream', '1', '--carrier-channels', str(lanes),
                                  '--bursts-per-au', str(count), '--delay-factor', str(delay),
                                  '--uhd-payload', mapping]
        fmt = 'dts-hd-2ch' if lbr else 'dts-uhd'
        info = json.loads(subprocess.check_output([args.tool, 'pack', fmt, source, out,
                                                   '--chunk-frames', '257', *options]))
        rate = clock * 4
        period = expected[0][1] * rate / count
        if period.denominator != 1 or (info['carrier_channels'], info['carrier_rate_hz']) != (lanes, rate):
            raise AssertionError(f'unexpected carrier configuration {info}')
        period = int(period)
        wire = out.read_bytes()
        out.unlink()
        for test, events in [(wire, []), interrupt(wire, period, count, 2 * lanes)]:
            es, starts = receive(receiver, test, lanes, rate, period, mapping, events, totals)
            if len(starts) != len(expected) * count + 1:
                raise AssertionError('unexpected number of burst boundaries')
            offset = 0
            for pts, duration, size, _, digest in expected:
                actual = 'SHA256:' + sha256(es[offset:offset + size]).hexdigest()
                if (starts[offset], starts[offset + size], actual) != (pts, pts + duration, digest):
                    raise AssertionError(f'{out.name}: carrier differs from MP4 at PTS {pts}')
                offset += size
            if offset != len(es):
                raise AssertionError('extra compressed data')
            totals.update(carrier_runs=1, bursts=len(starts) - 1, carrier_aus=len(expected))
        totals.update(configs=1)
        if lbr:
            continue
        if reader:
            check_sync(reader, root, args.pbr_sync, es, starts, audio.rate, expected, totals)
            continue

        # Only the continuous bytes extracted from the interrupted run go to this process.
        found = raw_timeline(args.raw_probe, root / 'received.dtsx', es, audio.rate)
        if found != expected:
            # The pinned reader counts logical audio bytes across the first
            # physical boundary. Record this separately from successful runs.
            if not (label.endswith('-pbr') and found and found[0][2] > expected[0][2]
                    and found[0][4] == 'SHA256:' + sha256(es[:found[0][2]]).hexdigest()):
                raise AssertionError(f'{out.name}: raw demuxer disagrees with MP4')
            totals.update(unmatched_pbr_runs=1, pbr_blocks=len(found), pbr_packets=len(expected))
            continue
        totals.update(raw_aus=len(found), raw_predictive=sum(not row[3] for row in found))


def verify(args, root):
    receiver = build(args, root)
    reader = build_sync(args.pbr_sync, root) if args.pbr_sync else None
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for label, audio, clock, modes in signals(root):
        if reader and not label.endswith('-pbr'):
            continue
        for mapping in (('lbr',) if audio.fourcc == b'dtse' else ('raw', 'fefe')):
            group = 'pbr' if label.endswith('-pbr') else audio.fourcc.decode()
            check(args, root, receiver, reader, label, mapping, audio, modes, clock,
                  stats.setdefault(f'{group}-{mapping}', Counter()))
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture')
    parser.add_argument('--iec', type=Path, required=True, help='bitstream-decoders iec.rs')
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--raw-probe', type=Path, help='FFprobe with DTS-UHD demuxer')
    mode.add_argument('--pbr-sync', type=Path, help='MediaInfoLib and ZenLib directory for PBR checks on macOS')
    parser.add_argument('--ffprobe', default='ffprobe', help='standard FFprobe for MP4')
    with tempfile.TemporaryDirectory() as work:
        verify(parser.parse_args(), Path(work))

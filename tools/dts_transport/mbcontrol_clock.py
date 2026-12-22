#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Type IV timing from IEC 61937-5 tables, received pause lengths and MP4 timestamps."""
import argparse
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
import json
from math import ceil
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from receiver_clock import build, cases, movie, mp4, packets, pcm_track, receive, timestamps
from verify_dts_transport import LBR_CARRIERS, PINS


def tables(pdf):
    if sha256(pdf.read_bytes()).hexdigest() != '20f9e8952a05db943e3b261fc90a7bcb85535210166abfc392746fc19706c0d8':
        raise ValueError('expected the IEC 61937-5:2006/AMD1:2019 preview cited in dts-transport-reference.md')

    def page(n, mode):
        return subprocess.check_output(['pdftotext', mode, '-f', n, '-l', n, pdf, '-'],
                                       encoding='utf-8')

    # Table 6 uses spaces as thousands separators. In Table 7 raw text order,
    # a merged field name follows the first code/value pair in each group.
    periods = {int(code): int(value.replace(' ', '')) for code, value in
               re.findall(r'^ *(\d) +([\d ]+)$', page('6', '-layout'), re.M)}
    fields = {}
    group = r'^(\d(?:, *\d)+)\n(\d \d)\n(\w+)\n((?:\d \d\n)+)'
    for bits, first, name, rest in re.findall(group, page('8', '-raw'), re.M):
        shift = min(map(int, bits.split(',')))
        rows = [first, *rest.splitlines()]
        fields[name] = {int(value): int(code) << shift for code, value in map(str.split, rows)}
    controls = {a | b | c: (count, index, delay)
                for count, a in fields['MaxBursts'].items()
                for index, b in fields['BurstIndex'].items() if index < count
                for delay, c in fields['DelayFactor'].items()}
    return periods, controls


def build_pause(args, root):
    for name in ('AEPackIEC61937.cpp', 'AEPackIEC61937.h'):
        data = (args.kodi / name).read_bytes()
        if sha256(data).hexdigest() != PINS['kodi/' + name]:
            raise ValueError(f'{name}: expected Kodi 21.3')
        (root / name).write_bytes(data)
    subprocess.run([args.cxx, '-std=c++20', '-I', root, Path(__file__).with_name('kodi_pause.cpp'),
                    root / 'AEPackIEC61937.cpp', '-o', root / 'pause'], check=True)
    return root / 'pause'


def kodi_gaps(pause, lanes, rate, audio_rate):
    width = lanes * 2

    def request(ms):
        gap = subprocess.check_output([pause, str(lanes), str(rate), str(audio_rate), str(ms)])
        frames = min(rate * ms // 1000, 61440 // width) // 3 * 3
        if len(gap) != frames * width:
            raise AssertionError(f'unexpected Kodi pause length {len(gap)}')
        # Kodi writes gap-length in the first pause payload only.
        *header, declared = struct.unpack_from('<5H', gap)
        if header != [0xf872, 0x4e1f, 3, 32] or declared != audio_rate * ms // 1000:
            raise AssertionError(f'unexpected Kodi pause header or gap-length for {ms} ms')
        return gap, declared

    gap, declared = request(23)
    duration = Fraction(len(gap), width * rate)
    actual = duration * audio_rate
    report = dict(declared=declared, elapsed=str(actual), difference=str(declared - actual))
    # When the packet buffer fills, a shorter request can produce exactly
    # the same pause train with a different claim about missing audio.
    shorter = ceil(duration * 1000)
    paired = None
    if shorter < 23:
        paired, other = request(shorter)
        if declared == other or gap[10:] != paired[10:]:
            raise AssertionError('expected only the first gap-length to change')
        report.update(paired_ms=shorter, paired_declared=other)
    return gap, paired, report


def with_pause(wire, gap, width, at):
    # The receiver marks a transition when it completes the frame containing Pd.
    first = at * width
    frames = len(gap) // width
    header = (8 + width - 1) // width
    events = [('Pause', at + header, header), ('Data', at + frames + header, frames)]
    return wire[:first] + gap + wire[first:], events


def pack(tool, source, name, mapping, rate, lanes, count, delay):
    out = source.with_suffix('.iec')
    fmt = 'dts-hd-2ch' if mapping == 'lbr' else 'dts-uhd'
    options = [] if mapping == 'lbr' else ['--coded-stream', '1', '--carrier-channels', str(lanes),
                                           '--bursts-per-au', str(count), '--delay-factor', str(delay),
                                           '--uhd-payload', mapping]
    info = json.loads(subprocess.check_output([tool, 'pack', fmt, source, out, '--chunk-frames', '257', *options]))
    if (info['carrier_channels'], info['carrier_rate_hz']) != (lanes, rate):
        raise AssertionError(f'{name}: unexpected carrier clock {info}')
    wire = out.read_bytes()
    out.unlink()
    if mapping == 'lbr' and sha256(wire).hexdigest() != LBR_CARRIERS[name]:
        raise AssertionError(f'{name}: differs from FFmpeg proposal 24424 before pause insertion')
    return wire


def compare(wire, received, expected, rate, lanes, count, delay, periods, controls, totals, seen):
    es, starts = received
    timeline = iter(starts.items())
    offset, start = next(timeline)
    normalized = bytearray(wire)
    for pts, duration, size, _, digest in expected:
        end = offset + size
        if start != pts or 'SHA256:' + sha256(es[offset:end]).hexdigest() != digest:
            raise AssertionError(f'received packet differs from MP4 at {pts}')
        for index in range(count):
            # The sniffer has removed the measured hold from these Pa times.
            # Address the same bursts on the original wire before gap insertion.
            at = int(start * rate * lanes * 2)
            pc = int.from_bytes(wire[at + 4:at + 6], 'little')
            code = (pc >> 8) & 7
            if pc & ~0x700 != (0x811 if delay else 0x11):
                raise AssertionError(f'unexpected Type IV profile at {at}')
            period = Fraction(periods[code], rate * (lanes // 2))
            offset, following = next(timeline)
            if following - start != period:
                raise AssertionError(f'Pa spacing differs from Table 6 at {at}')
            if delay:
                control = wire[at + 9]  # High byte of the first little-endian payload word.
                bursts, ordinal, factor = controls[control]
                if (bursts, ordinal) != (count, index):
                    raise AssertionError(f'unexpected Table 7 burst count or index at {at}')
                seen.add(control)
                # Section 5.3.5.2. Compare the deadline inferred from each Pa
                # with the FFprobe packet endpoint plus the requested delay.
                deadline = start + period * (bursts - ordinal) + period * bursts / factor
                target = pts + duration + duration / delay
                if deadline != target:
                    raise AssertionError(f'Pa at byte {at}: nominal output {deadline} s, expected {target} s')
                normalized[at + 9] = 0
                totals.update(deadlines=1)
            start = following
        if offset != end or start != pts + duration:
            raise AssertionError(f'AU end differs from MP4 at {pts}')
    if offset != len(es) or next(timeline, None) is not None:
        raise AssertionError('extra compressed data or bursts')
    totals.update(configs=1, aus=len(expected), bursts=len(starts) - 1, carrier_bytes=len(wire))
    return normalized


def verify(args, root):
    periods, controls = tables(args.pdf)
    receiver, pause = build(args, root), build_pause(args, root)
    subprocess.run([args.fixture, root], check=True)
    stats, seen, pauses = {}, {'raw': set(), 'fefe': set()}, {}
    gap_samples, paired_events = {}, Counter()
    for name, audio, clock, modes in cases(root):
        if audio.fourcc == b'dtsl':
            continue
        if len(audio.samples) == 1:
            audio = replace(audio, samples=audio.samples * 2)
        lbr = audio.fourcc == b'dtse'
        source = root / 'source.mp4'
        source.write_bytes((movie if lbr else mp4)(pcm_track(), audio, fragmented=audio.rate > 48000,
                                                   fragment_size=2)[0])
        expected = timestamps(*packets(args.ffprobe, source))
        if lbr:
            source = root / 'source.es'
            source.write_bytes(b''.join(audio.samples))
        rate = clock * 4
        for lanes, count in sorted({(lanes, count) for lanes, count, _ in modes}):
            width = 2 * lanes
            gap, paired, report = kodi_gaps(pause, lanes, rate, audio.rate)
            gap_samples[f'{lanes}ch-{rate}-{audio.rate}'] = report
            pauses[f'{lanes}ch-{rate}'] = len(gap) // width
            at = int(expected[1][0] * rate)
            period = expected[0][1] * rate / count
            for mapping in (('lbr',) if lbr else ('raw', 'fefe')):
                totals = stats.setdefault(f'{audio.fourcc.decode()}-{mapping}', Counter())
                baseline = None
                for delay in ((0,) if lbr else (1, 2, 4, 8)):
                    wire = pack(args.tool, source, name, mapping, rate, lanes, count, delay)
                    interrupted, events = with_pause(wire, gap, width, at)
                    received = receive(receiver, interrupted, lanes, rate, period, mapping, events, totals)
                    if paired is not None:
                        control, _ = with_pause(wire, paired, width, at)
                        alternate = receive(receiver, control, lanes, rate, period, mapping, events, paired_events)
                        if alternate != received:
                            raise AssertionError(f'{name}: changing gap-length affected received audio or timing')
                    normalized = compare(wire, received, expected, rate, lanes, count, delay,
                                         periods, controls, totals, seen.get(mapping))
                    if baseline is not None and normalized != baseline:
                        raise AssertionError(f'{name}: changing DelayFactor affected bytes outside MBControl')
                    baseline = normalized
    if any(values != controls.keys() for values in seen.values()):
        raise AssertionError('incomplete MBControl coverage')
    print(json.dumps(dict(control_bytes_per_mapping=len(controls), pause_frames=pauses,
                          gap_samples=gap_samples, paired_events=paired_events, results=stats), indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture')
    parser.add_argument('--iec', type=Path, required=True, help='bitstream-decoders iec.rs')
    parser.add_argument('--kodi', type=Path, required=True, help='directory with Kodi 21.3 AEPackIEC61937 sources')
    parser.add_argument('--pdf', type=Path, required=True, help='IEC 61937-5:2006/AMD1:2019 preview')
    parser.add_argument('--ffprobe', default='ffprobe')
    parser.add_argument('--cxx', default='c++')
    with tempfile.TemporaryDirectory() as work:
        verify(parser.parse_args(), Path(work))

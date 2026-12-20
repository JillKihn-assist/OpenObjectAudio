#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline decoding and USAC cross-checks for a subset of MPEG-H LC stereo FD."""
import argparse
from bisect import bisect_left
from hashlib import sha256
import json
import math
from pathlib import Path
import re
import struct
import subprocess
import tempfile

import numpy as np

from verify_mpegh_signal import N, RATE, align, bits, usac


class Tables:
    """Use the same VLC, arithmetic and scalefactor-band tables as FFmpeg 9.1."""

    def __init__(self, path):
        source = path.read_bytes()
        if sha256(source).hexdigest() != 'dc26f9316026cd807617db09c72424ae2b19b07a1d9c19a45cc05ab9617a32ce':
            raise ValueError('Expected unmodified FFmpeg n9.1 libavcodec/aactab.c')
        text = source.decode()

        def table(name):
            body = text.split(name + '[', 1)[1].split('=', 1)[1].split(';', 1)[0]
            return [int(x, 0) for x in re.findall(r'0x[0-9a-fA-F]+|[0-9]+', body)]

        self.offsets = table('swb_offset_1024_48')
        codes = table('ff_aac_scalefactor_code')
        widths = table('ff_aac_scalefactor_bits')
        self.deltas = {f'{code:0{width}b}': i - 60
                       for i, (code, width) in enumerate(zip(codes, widths))}
        self.keys = table('ff_aac_ac_hash_m')
        self.fallback = table('ff_aac_ac_lookup_m')
        self.msb = table('ff_aac_ac_msb_cdfs')
        self.lsb = table('ff_aac_ac_lsb_cdfs')

    def model(self, context):
        index = bisect_left(self.keys, context << 8)
        key = self.keys[index]
        row = key & 255 if key >> 8 == context else self.fallback[index]
        return self.msb[17 * row:17 * (row + 1)]


class Reader:
    def __init__(self, data):
        self.data, self.pos = data, 0

    def take(self, count):
        end = self.pos + count
        if end > len(self.data):
            raise ValueError(f'truncated at bit {self.pos}, need {count} bits')
        value = self.data[self.pos:end]
        self.pos = end
        return value

    def read(self, count):
        return int(self.take(count), 2)

    def expect(self, pattern, field):
        if self.take(len(pattern)) != pattern:
            raise ValueError(f'unsupported {field} at bit {self.pos - len(pattern)}')

    def finish(self):
        padding = self.data[self.pos:]
        if len(padding) >= 8 or '1' in padding:
            raise ValueError(f'unexpected trailing data at bit {self.pos}')


def preroll_config(data):
    """Check the supported configuration and retain it if preroll is declared."""
    r = Reader(data)
    if not 11 <= r.read(8) <= 14:
        raise ValueError('expected MPEG-H LC level 1–4')
    r.expect('00011' '001' '00', 'sampling frequency, frame length or delay compensation')
    r.expect('00' '000010', 'reference layout (expected CICP 2)')
    r.expect('00000' '000' '00001' '0', 'signal groups (expected one stereo bed)')
    extra = r.read(4)
    if extra > 1:
        raise ValueError('expected a single channel pair with optional AudioPreRoll')
    r.expect('0', 'element lengths')
    if extra:
        r.expect('11' '0011' '0000' '00', 'extension element')
    r.expect('01', 'audio element')
    r.expect('0000' '00' '0' '0', 'core tools or channel shift')
    r.expect('0', 'configuration extensions')
    r.finish()
    return data if extra else ''


def spectrum(reader, tables, pairs):
    """Decode one independent long window (23003-3, §7.4)."""
    quantized = np.zeros(2 * pairs)
    if not pairs:
        return quantized
    # Half-open interval. The range decoder looks 14 bits beyond the
    # arithmetic payload. Only the consumed bits may advance the AU reader.
    data = reader.data + '0' * 14
    p = reader.pos
    low, high = 0, 65536
    code = int(data[p:p + 16], 2)
    p += 16

    def symbol(cdf):
        nonlocal p, low, high, code
        span = high - low
        ceiling = high
        for value, probability in enumerate(cdf):
            floor = low + (probability * span >> 14)
            if code >= floor:
                low, high = floor, ceiling
                break
            ceiling = floor
        while high <= 32768 or low >= 32768 or (low >= 16384 and high <= 49152):
            if p >= len(data):
                raise ValueError('truncated arithmetic spectrum')
            origin = 0 if high <= 32768 else 32768 if low >= 32768 else 16384
            low, high = 2 * (low - origin), 2 * (high - origin)
            code = 2 * (code - origin) + int(data[p])
            p += 1
        return value

    history = [0]
    for i in range(pairs):
        # Independence resets all previous-frame context nibbles to zero.
        context = history[-1]
        if i > 3 and sum(history[-3:]) < 5:
            context += 65536
        level = 0
        while (msb := symbol(tables.model(context + (min(level, 7) << 17)))) == 16:
            level += 1
            # Restrict the offline decoder to 13-bit coefficient magnitudes.
            if level > 11:
                raise ValueError('unsupported spectral magnitude')
        if level and not msb:  # ARITH_STOP
            break
        a, b = msb % 4, msb // 4
        for _ in range(level):
            row = 1 if not a else 0 if not b else 2
            tail = symbol(tables.lsb[4 * row:4 * (row + 1)])
            a, b = 2 * a + tail % 2, 2 * b + tail // 2
        history.append(min(15, a + b + 1))
        quantized[2 * i:2 * i + 2] = a, b
    reader.take(p - 14 - reader.pos)
    for i in np.flatnonzero(quantized):
        if not reader.read(1):
            quantized[i] *= -1
    return quantized


def channel_pair(data, tables):
    """Decode the FD pair and retain a USAC projection for cross-checking."""
    coefficients = np.zeros((N, 2))
    r = Reader(data)
    r.expect('00' '0' '1', 'core modes, TNS or separate windows')
    r.expect('000', 'window (expected long sine)')
    left = r.read(6)
    right = left if r.read(1) else r.read(6)
    r.expect('00', 'stereo prediction or mid/side')
    result = '1' + data[:r.pos]
    arithmetic_end = 0
    r.expect('0', 'common LTPF')
    for ch, bands in enumerate((left, right)):
        if bands >= len(tables.offsets):
            raise ValueError('max_sfb exceeds 48 kHz long-window limit')
        gain = r.take(8)
        r.expect('000', 'LTPF or alias symmetry')
        start = r.pos
        scales = [int(gain, 2)] if bands else []
        for _ in range(1, bands):
            word = r.take(1)
            while word not in tables.deltas:
                word += r.take(1)
            scales.append(scales[-1] + tables.deltas[word])
            if not 0 <= scales[-1] <= 255:
                raise ValueError('invalid scale factor')
        q = spectrum(r, tables, tables.offsets[bands] // 2)
        levels = np.repeat(scales, np.diff(tables.offsets[:bands + 1]))
        coefficients[:len(q), ch] = q * np.cbrt(abs(q)) * np.exp2((levels - 100) / 4)
        r.expect('0', 'FAC')
        result += gain + data[start:r.pos]
        if bands:
            arithmetic_end = len(result) - np.count_nonzero(q) - 1  # Before signs and FAC.
    r.finish()
    # FFmpeg 9.1 rewinds 14 bits after arithmetic decoding, but its checked
    # reader advances at most 8 bits past the packet. Supply any missing
    # lookahead only to the USAC comparison, after validating the source AU.
    projected = align(result)
    if arithmetic_end + 14 > len(projected) * 8 + 8:
        projected += b'\0'
    return coefficients, projected


class Synthesis:
    """Factor the IMDCT cosine into pre/post rotations and a 2N inverse FFT."""

    def __init__(self):
        angle = np.pi / N
        shift = (N + 1) / 2
        n = np.arange(2 * N)[:, None]
        self.pre = np.exp(1j * angle * shift * n[:N])
        self.post = (np.exp(0.5j * angle * (n + shift)) * np.sin(angle * (n + 0.5) / 2)
                     * (2 / 32768))
        self.overlap = np.zeros((N, 2))

    def push(self, coefficients):
        rotated = np.fft.ifft(self.pre * coefficients, n=2 * N, axis=0)
        block = (self.post * rotated).real
        pcm = block[:N] + self.overlap
        self.overlap = block[N:]
        return pcm.astype('<f4').tobytes()


def access_units(payload, configuration, preroll, tables):
    r = Reader(payload)
    r.expect('1', 'dependent frame')
    if configuration and r.read(1):
        if not preroll or preroll['apply_crossfade'] or len(preroll['frames']) != 1:
            raise ValueError('expected one initial preroll AU without crossfade')
        r.expect('0', 'default extension length')
        size = r.read(8)
        if size == 255:
            size = 253 + r.read(16)
        r.take(size * 8)
        index = preroll['config_bit_offset']
        if preroll['config_bytes'] and payload[index:index + 8 * preroll['config_bytes']] != configuration:
            raise ValueError('preroll configuration change')
        inner, = preroll['frames']
        index = inner['bit_offset']
        prior = payload[index:index + 8 * inner['bytes']]
        yield from access_units(prior, configuration, None, tables)
    yield channel_pair(payload[r.pos:], tables)


def read_stream(tool, path, track, data, tables):
    args = [tool, 'inspect', 'mpegh', path]
    if track is not None:
        args += ['--coded-stream', str(track)]
    frames, ranges, pcm = [], [], bytearray()
    synthesis = Synthesis()
    configuration = None
    elapsed = 0
    with subprocess.Popen(args, stdout=subprocess.PIPE) as process:
        for line in process.stdout:
            row = json.loads(line)
            kind = row.get('type')
            if kind in (6, 14, 17):
                continue
            if row.get('label', 1) > 16:
                raise ValueError('expected a main stream')
            if kind not in (1, 2, None):
                raise ValueError(f'unsupported MHAS packet type {kind}')
            offset = row.get('packet_file_offset', row.get('mp4_offset', row['offset']))
            if row['bytes'] > 65536:
                raise ValueError('expected short stereo access units')
            payload = bits(data[offset + row.get('header_bytes', 0):offset + row['bytes']])
            if 'config' in row:
                if configuration is not None:
                    raise ValueError('expected one configuration and one main stream')
                if kind == 1:
                    configuration = preroll_config(payload)
                    continue
                pos = row['config_file_offset']
                length = int.from_bytes(data[pos - 2:pos], 'big')
                configuration = preroll_config(bits(data[pos:pos + length]))
            if configuration is None or len(ranges) >= 4096:
                raise ValueError('expected configured clip of up to 4096 access units')
            if ranges and 'preroll' in row:
                raise ValueError('midstream preroll')
            try:
                for coefficients, projected in access_units(payload, configuration, row.get('preroll'), tables):
                    pcm.extend(synthesis.push(coefficients))
                    frames.append(projected)
            except ValueError as error:
                raise ValueError(f'AU {len(ranges)}: {error}') from error
            t = row['timing']
            start, count = t['first_sample'], t['samples']
            if track is not None:
                clock = row['timescale'], row['decode_time'], row['duration']
                if clock != (RATE, elapsed, count):
                    raise ValueError(f'expected continuous 48 kHz MP4 media time, got {clock}')
            elapsed += count
            ranges.append(((len(frames) - 1) * N + start, count))
        if process.wait() or not ranges:
            raise ValueError('MPEG-H inspection failed or no audio frames')
    return frames, ranges, pcm


def boxes(data, name):
    # Only ordinary, explicit-size boxes in the selected MP4 path.
    pos = 0
    while pos < len(data):
        size = int.from_bytes(data[pos:pos + 4], 'big')
        if size < 8 or size > len(data) - pos:
            raise ValueError('expected a bounded 32-bit MP4 box')
        if data[pos + 4:pos + 8] == name:
            yield data[pos + 8:pos + size]
        pos += size


def media_edit(data, track, total):
    movie, = boxes(memoryview(data), b'moov')
    if next(boxes(movie, b'mvex'), None) is not None:
        raise ValueError('fragmented MP4 is outside the edit model')
    tracks = list(boxes(movie, b'trak'))
    edits = list(boxes(tracks[track], b'edts'))
    if not edits:
        return 0, total
    container, = edits
    edit, = boxes(container, b'elst')
    header, = boxes(movie, b'mvhd')
    if len(header) < 24 or header[0] > 1:
        raise ValueError('unsupported movie header')
    timescale, = struct.unpack_from('>I', header, 20 if header[0] else 12)
    if len(edit) == 20:
        version, count, length, begin, rate = struct.unpack('>IIIiI', edit)
        valid = version == 0
    elif len(edit) == 28:
        version, count, length, begin, rate = struct.unpack('>IIQqI', edit)
        valid = version == 1 << 24
    else:
        raise ValueError('expected one edit list entry')
    if not valid or count != 1 or rate != 65536 or begin < 0 or not timescale:
        raise ValueError('expected one non-empty unit-rate media edit')
    samples, remainder = divmod(length * RATE, timescale)
    if not samples or remainder or begin + samples > total:
        raise ValueError('edit does not identify a whole-sample range in the media')
    return begin, samples


def decode(args, path, track, tables, directory):
    with path.open('rb') as source:
        data = source.read(16 * 1024 * 1024 + 1)
    if len(data) > 16 * 1024 * 1024:
        raise ValueError('clip exceeds 16 MiB')
    snapshot = directory / 'input'
    snapshot.write_bytes(data)
    frames, ranges, pcm = read_stream(args.streams, snapshot, track, data, tables)
    total = sum(count for _, count in ranges)
    edit = media_edit(data, track, total) if track is not None else (0, total)
    projected = directory / 'projected.m4a'
    projected.write_bytes(usac(frames))
    check = subprocess.check_output([args.ffmpeg, '-v', 'error', '-xerror', '-ignore_editlist', '1',
                                     '-i', projected, '-map', '0:1', '-f', 'f32le', 'pipe:1'])
    if len(check) != len(pcm):
        raise ValueError(f'unexpected USAC synthesis length: {len(check)} bytes')
    error = abs(np.frombuffer(pcm, '<f4') - np.frombuffer(check, '<f4'))
    peaks = error.reshape(-1, 2).max(axis=0)
    if not np.all(peaks <= 1e-6):
        raise ValueError(f'USAC synthesis mismatch: {peaks}')
    media = b''.join(pcm[start * 8:(start + count) * 8] for start, count in ranges)
    begin, samples = edit
    report = {'main_aus': len(ranges), 'preroll_aus': len(frames) - len(ranges),
              'media_samples': total, 'edit_start': begin, 'output_samples': samples,
              'usac_max_error': peaks.tolist()}
    return media, media[begin * 8:(begin + samples) * 8], report


# Independent FD pairs. Each coefficient is (bin, signed quantized value,
# effective scale factor). Use different band counts on the two channels,
# nonzero scale-factor differences, arithmetic escapes and early stops.
VARIABLE = [
    ('880c909c17d85f2d1688dc908b28c00003f1a478f5bf373ec0',
     ([(0, 4, 156), (1, -3, 156), (6, 2, 154), (7, 5, 154), (11, -10, 159)],
      [(22, -7, 163), (23, 1, 163), (26, 4, 163)])),
    ('88c410900000000000001b4eb700847fffffffffffffffffffffffffffffffff2fa2029a558bb8fd80',
     ([(6, -9, 144), (7, 24, 144), (801, -5, 144)],
      [(5, 3, 169), (7, -1, 169)])),
]

# One band per channel. The final arithmetic segment occupies three bits
# and has no sign bits, so it ends very close to the USAC sample boundary.
SHORT = ('88062f03a9a060', ([(0, 1, 188)], []))


def reference(spectra):
    """Direct sine-windowed IMDCT and overlap-add, independent of the bit reader."""
    previous = [[0.0] * N for _ in range(2)]
    pcm = []
    for pair in spectra:
        channels = []
        for ch, coefficients in enumerate(pair):
            block = [0.0] * (2 * N)
            for k, value, scale in coefficients:
                level = math.copysign(abs(value) ** (4 / 3), value) * 2 ** ((scale - 100) / 4)
                for n in range(2 * N):
                    phase = math.pi / N * (n + 0.5 + N / 2) * (k + 0.5)
                    window = math.sin(math.pi / (2 * N) * (n + 0.5))
                    block[n] += level / (32768 * N) * math.cos(phase) * window
            channels.append([a + b for a, b in zip(previous[ch], block)])
            previous[ch] = block[N:]
        pcm.extend(zip(*channels))
    return pcm


def compare(pcm, expected):
    if len(pcm) != len(expected) * 8:
        raise ValueError(f'expected {len(expected)} stereo samples, got {len(pcm)} bytes')
    peaks = [0.0, 0.0]
    for n, (actual, wanted) in enumerate(zip(struct.iter_unpack('<ff', pcm), expected)):
        for ch in range(2):
            error = abs(actual[ch] - wanted[ch])
            if not error <= 1e-6:
                raise ValueError(f'sample {n}, channel {ch}: {actual[ch]} vs {wanted[ch]}')
            peaks[ch] = max(peaks[ch], error)
    return peaks


def verify(args, tables, directory):
    from verify_mpegh_signal import BINS, PREROLL, TRIM_END, TRIM_START, check_stream, frame
    from mpegh_mp4 import CFG, SYNC, packet

    def tones(pair):
        return [[(k, 1 if gain > 0 else -1, abs(gain))] for k, gain in zip(BINS, pair)]

    gains = [gain for gain in ((188, 184), (-184, 180), (184, -184)) for _ in range(4)]
    spectra = [tones(gain) for gain in gains]
    cold = reference(spectra)
    warm = reference([tones(PREROLL), *spectra])[N:]
    checks = {}
    path = directory / 'clip'
    sequences = {'variable': VARIABLE, 'short_repeated': [SHORT, SHORT],
                 'short_mixed': [VARIABLE[0], SHORT, VARIABLE[1], SHORT]}
    cases = [('mhas', cold[TRIM_START:-TRIM_END], 0),
             ('mhm1', warm[TRIM_START:-TRIM_END], N - TRIM_START), ('mha1', warm, N)]
    cases.extend((name, reference([s for _, s in seq]), 0) for name, seq in sequences.items())
    for kind, expected, skip in cases:
        if kind in sequences:
            frames = (packet(2, bytes.fromhex(code)) for code, _ in sequences[kind])
            path.write_bytes(SYNC + CFG + b''.join(frames))
        else:
            check_stream(args.streams, path, gains, kind)
        track = 1 if kind in ('mhm1', 'mha1') else None
        media, output, report = decode(args, path, track, tables, directory)
        # Check the first overlap even when the edit skips the whole first AU.
        report['media_max_error'] = compare(media, expected)
        report['output_max_error'] = compare(output, expected[skip:])
        checks[kind] = report

    # These AUs have valid MHAS boundaries. Reject unsupported syntax before
    # normalization removes the corresponding tool flags.
    good = bits(frame(gains[0]))
    short = bits(bytes.fromhex(SHORT[0]))
    invalid = {'dependent': '0' + good[1:], 'tns': good[:3] + '1' + good[4:],
               'common_ltpf': good[:17] + '1' + good[18:],
               'alias_symmetry': good[:27] + '1' + good[28:],
               'truncated': good[:-8], 'short_truncated': short[:-8], 'short_extra': short + '0' * 8}
    for name, payload in invalid.items():
        data = SYNC + CFG + packet(2, align(payload))
        path.write_bytes(data)
        try:
            read_stream(args.streams, path, None, data, tables)
        except ValueError:
            continue
        raise ValueError(f'unexpectedly accepted {name} AU')
    checks['rejected'] = list(invalid)
    return checks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--streams', default='ooa_streams')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--aactab', type=Path, required=True, help='FFmpeg n9.1 libavcodec/aactab.c')
    parser.add_argument('--input', type=Path, help='convert a local MPEG-H clip instead of running checks')
    parser.add_argument('--coded-stream', type=int, help='zero-based MP4 track index (omit for raw MHAS)')
    parser.add_argument('--output', type=Path, help='new interleaved stereo f32le file at 48000 Hz')
    args = parser.parse_args()
    if bool(args.input) != bool(args.output):
        parser.error('provide --input and --output together')
    if args.coded_stream is not None and (not args.input or args.coded_stream < 0):
        parser.error('--coded-stream requires --input and a non-negative index')
    try:
        tables = Tables(args.aactab)
        with tempfile.TemporaryDirectory() as tmp:
            if args.input:
                _, output, report = decode(args, args.input, args.coded_stream, tables, Path(tmp))
                with args.output.open('xb') as target:
                    target.write(output)
            else:
                report = verify(args, tables, Path(tmp))
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    print(json.dumps(report))


if __name__ == '__main__':
    main()

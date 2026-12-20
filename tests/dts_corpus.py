# SPDX-License-Identifier: Apache-2.0
"""Check the public-domain foo86/dcadec-samples corpus at 8665d5718888f2b9192516f86014cc3642ed653a.

python3 -B tests/dts_corpus.py build/ooa_streams /path/to/dcadec-samples [--ffmpeg ffmpeg]
python3 -B tests/dts_corpus.py build-core/ooa_streams /path/to/dcadec-samples --native --ffmpeg ffmpeg
The corpus and optional reference executable must already be available locally.
"""

import argparse
from binascii import crc_hqx
import math
import struct
import subprocess
import wave
from pathlib import Path

from fixtures.dts_embedded import bits, multiplex, split
from streams_oracle import worker


# Native libavcodec channel order, using the corpus's mono WAV suffixes.
WAV_ORDER = {
    6: ('L', 'R', 'C', 'LFE', 'Ls', 'Rs'),
    7: ('L', 'R', 'C', 'LFE', 'Cs', 'Ls', 'Rs'),
    8: ('L', 'R', 'C', 'LFE', 'Lsr', 'Rsr', 'Lss', 'Rss'),
}
ALIASES = {'FL': 'L', 'FR': 'R', 'FC': 'C', 'BC': 'Cs'}


def unpack(path):
    """Extract the elementary stream and the first presentation's timing."""
    data = path.read_bytes()
    offset = 0
    chunks = {}
    while offset < len(data):
        key, size = struct.unpack_from('>8sQ', data, offset)
        offset += 16
        if offset + size > len(data):
            raise ValueError(f'{path} truncated {key!r}')
        chunks[key] = data[offset:offset + size]
        offset += size
    header = chunks[b'AUPR-HDR']
    rate = int.from_bytes(header[3:6], 'big')
    units, block = struct.unpack_from('>IH', header, 6)
    length = int.from_bytes(header[12:17], 'big')
    delay, = struct.unpack_from('>H', header, 19)
    # The corpus labels each encoding tool in the filename. X96 occurs
    # both in a 96/24 Core and in the HRA extension substream.
    family = path.stem.split('_', 1)[0]
    if b'EXTSS_MD' in chunks:
        profile = 'hd_ma' if family == 'xll' else 'hd_hra'
    else:
        profile = {'core': 'core', 'xch': 'es', 'x96': '96_24'}[family]
    return chunks[b'STRMDATA'], profile, rate, units, block, delay, length


def compare_wave(path, pcm, channel, rate, delay, length, lossless):
    with wave.open(str(path), 'rb') as wav:
        width = wav.getsampwidth()
        if (wav.getnchannels(), wav.getframerate(), wav.getnframes()) != (1, rate, length):
            raise AssertionError(f'{path} timing or channel count differs from AUPR-HDR')
        data = wav.readframes(length)
    scale = 1 << (width * 8 - 1)
    total = 0
    active = False
    for i in range(length):
        expected = int.from_bytes(data[i * width:(i + 1) * width], 'little', signed=True)
        sample = pcm[delay + i][channel] * scale
        if lossless and sample != expected:
            raise AssertionError(f'{path} lossless sample {i} differs by {sample - expected} LSB')
        # Compare lossy float output in the integer WAV's representable range.
        actual = max(-scale, min(scale - 1, round(sample)))
        total += (actual - expected) ** 2
        active |= actual != 0
    if not active:
        raise AssertionError(f'{path} decoded to silence')
    return math.sqrt(total / length)


def check_native_core(tool, path, stream, ffmpeg):
    raw, meta = worker(tool, 'dts-core', stream, 'decode')
    if (meta['backend_profile'] != 'native_core' or meta['height_units'] or meta['fallback_units'] or
            meta['speakers'] != ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'] or
            (meta['frames'], meta['sample_rate'], meta['access_units']) != (3072, 48000, 6)):
        raise AssertionError(f'{path}: unexpected Core presentation {meta}')
    frames = list(struct.iter_unpack('<6f', raw))
    if len(frames) != meta['frames'] or not all(any(ch) for ch in zip(*frames)):
        raise AssertionError(f'{path}: truncated or silent Core output')
    if ffmpeg:
        args = [ffmpeg, '-v', 'error', '-nostdin', '-xerror', '-core_only', '1']
        cmd = ['-f', 'dts', '-i', '-', '-f', 'f32le', '-']
        fixed = subprocess.check_output([*args, '-flags', '+bitexact', *cmd], input=stream)
        floating = subprocess.check_output([*args, '-cpuflags', '0', *cmd], input=stream)
        if len(raw) != len(fixed) or len(raw) != len(floating):
            raise AssertionError(f'{path}: Core reference length mismatch')
        peak = 0
        for i, (actual, ref, alt) in enumerate(zip(frames, struct.iter_unpack('<6f', fixed),
                                                   struct.iter_unpack('<6f', floating))):
            if actual[:3] != ref[:3] or actual[4:] != ref[4:]:
                raise AssertionError(f'{path}: full-band Core difference at {i}')
            peak = max(peak, abs(actual[3] - alt[3]) * 2**23)
        if peak > 2:
            raise AssertionError(f'{path}: LFE differs by {peak:g} Q23 units')
        print(f'{path.stem} native_core 5 full-band channels exact, LFE peak {peak:g} Q23 units')
    return frames


def protected(text, skip=0):
    length = (len(text) + 7) // 8
    data = int(text.ljust(length * 8, '0'), 2).to_bytes(length, 'big')
    return data + struct.pack('>H', crc_hqx(data[skip:], 0xffff))


def reassign_xxch(stream, units, rate, primary, extra, groups):
    """Keep the corpus's two nonzero extra signals and the original inverse mix."""
    width = max(primary, extra).bit_length()
    left, right = (8, 16) if primary == 0x3f else (0x200, 0x400)
    stride = len(stream) // units
    for offset in range(0, len(stream), stride):
        core, payload = split(stream[offset:offset + stride])
        # Table E-2 constructions 5, 9, 13. Preserve the XBR or X96
        # component and its protected header, if present.
        start = payload.index(bytes.fromhex('47004a03'))
        end = payload.index(bytes.fromhex('1d95f262')) if rate == 96000 else len(payload)
        xbr, payload, x96 = payload[:start], payload[start:end], payload[end:]
        # Tables 6-21 and 6-23. The single set has 90 bits of coding
        # parameters after its downmix matrix. Keep those and the audio.
        header = bits((19 * 8, int.from_bytes(payload[11:30], 'big')))
        if (payload[4] >> 2 != 10 or
                header[:59] != bits((7, 20), (3, 1), (5, 6), (2, 3), (6, 55),
                                    (11, 0x200), (11, 0x400), (7, 119), (7, 119))):
            raise AssertionError('expected the 11-bit 5+2 XXCH fixture')
        body = bits((3, 1), (width - 6, extra >> 6), (2, 3), (6, 55),
                    (width, left), (width, right), (7, 119), (7, 119)) + header[59:149]
        size = (7 + len(body) + 7) // 8 + 2
        data = protected(bits((7, size - 1)) + body) + payload[32:]
        size = (60 + width + 7) // 8 + 2
        frame = bits((32, 0x47004a03), (6, size - 1), (1, 1), (5, width - 1),
                     (2, 0), (14, len(data) - 1), (width, primary))
        xxch = protected(frame, 4) + data
        xxch += bytes(-len(xxch) % 4)
        components = 0x41 | (0x20 if xbr else 0) | (0x80 if x96 else 0)
        desc = bits((3, 0), (5, 23), (4, 13 if x96 else 12), (8, 7), (4, 9), (2, 3),
                    (16, groups), (3, 0), (4, 0), (12, components))
        desc += bits(*[(n, len(part) - 1) for n, part in ((14, xbr), (14, xxch), (12, x96)) if part])
        yield core + multiplex([(desc, xbr + xxch + x96)], order=(0,), masks=(1,), links=(0,))


def check_xxch_positions(tool, path, ffmpeg):
    stream, _, rate, units, block, _, _ = unpack(path)
    # Positions are specified by Table 6-22. FFmpeg maps several of
    # them to the same WAVE label, so check the DTS identities separately.
    variants = [
        (0x180, 0x040, ['Lsr', 'Rsr']), (0x1800, 0x200, ['FLC', 'FRC']),
        (0xa000, 0x020, ['TFL', 'TFR']), (0x300000, 0x2000, ['TML', 'TMR']),
        (0x1800000, 0x8000, ['TBL', 'TBR']), (0x60000, 0x400, ['WL', 'WR']),
        (0x4040, 0x090, ['BC', 'TFC']),
    ]
    count = 0
    for primary, groups, pair in ((0x3f, 0xf, ['Ls', 'Rs']), (0x627, 0x80b, ['Lss', 'Rss'])):
        for extra, group, added in variants:
            data = b''.join(reassign_xxch(stream, units, rate, primary, extra, groups | group))
            raw, meta = worker(tool, 'dts-hra', data, 'decode')
            fixed = subprocess.check_output([ffmpeg, '-nostdin', '-v', 'error', '-xerror', '-flags', '+bitexact',
                                             '-f', 'dts', '-i', '-', '-f', 'f32le', '-'], input=data)
            # DTS output order and the reference's WAVE order.
            front = ['FL', 'FR', 'FC', 'LFE']
            roles = front + pair + added
            if extra == 0x4040:
                wave_tail = ['BC', *pair, 'TFC']
                if primary == 0x627:
                    roles = front + wave_tail
            elif extra in (0x180, 0x1800) or (extra == 0x60000 and primary == 0x627):
                wave_tail = added + pair
            else:
                wave_tail = pair + added
            if (meta['speakers'] != roles or meta['sample_rate'] != rate or meta['frames'] != block * units
                    or meta['channels'] != 8 or meta['access_units'] != units or meta['height_units']
                    or meta['backend_profile'] != 'native_hra' or meta['fallback_units']
                    or len(raw) != len(fixed) or len(raw) != units * block * 32):
                raise AssertionError(f'XXCH {primary:#x}+{extra:#x}: {meta}')
            actual = list(zip(*struct.iter_unpack('<8f', raw)))
            expected = dict(zip(front + wave_tail, zip(*struct.iter_unpack('<8f', fixed))))
            for role, samples in zip(roles, actual):
                if not any(samples) or samples != expected[role]:
                    raise AssertionError(f'XXCH {primary:#x}+{extra:#x}: {role} mismatch or silence')
            count += len(raw) // 4
    print(f'{path.stem} reassigned speaker masks: {count} channel samples exact with FFmpeg')

    # FFmpeg 9.1 aliases Ls/Rs and Lss/Rss to a single WAVE pair.
    # Moving both pairs together keeps the original matrix and PCM order.
    both = b''.join(reassign_xxch(stream, units, rate, 0x3f, 0x600, 0x80f))
    original, _ = worker(tool, 'dts-hra', stream, 'decode')
    raw, meta = worker(tool, 'dts-hra', both, 'decode')
    if meta['speakers'] != ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs', 'Lss', 'Rss'] or raw != original:
        raise AssertionError(f'{path}: distinct surround and side feeds differ from the original signals')
    print(f'{path.stem} Ls/Rs plus Lss/Rss: {len(raw) // 4} channel samples exact with the original stream')


def check(tool, path, ffmpeg, native=False):
    stream, profile, rate, units, block, delay, length = unpack(path)
    mode = 'dts'
    if native:
        has_core = stream.startswith(bytes.fromhex('7ffe8001'))
        if has_core:
            core = check_native_core(tool, path, stream, ffmpeg)
            if profile == 'core':
                # Standalone LFE filter choice differs from the corpus reference.
                rms = compare_wave(path.parent / 'reference' / f'{path.stem}_LFE.wav',
                                   core, 3, rate, delay, length, False)
                print(f'{path.stem} Core LFE vs independent WAV: RMS {rms:.3f} LSB')
        if profile == 'hd_ma':
            mode = 'dts-xll-core' if has_core else 'dts-xll'
            profile = 'native_xll_core' if has_core else 'native_xll_bed'
        elif profile == 'es':
            mode, profile = 'dts-es', 'native_es'
        elif profile == '96_24':
            mode, profile = 'dts-96-24', 'native_96_24'
        elif profile == 'hd_hra':
            mode, profile = 'dts-hra', 'native_hra'
        else:
            return int(has_core), 0, 0
    raw, meta = worker(tool, mode, stream, 'decode')
    if native and path.stem.startswith('x96_xch_'):
        explicit, details = worker(tool, 'dts-96-24', stream, 'decode')
        if explicit != raw or details != dict(meta, backend_profile='native_96_24'):
            raise AssertionError(f'{path}: X96 presentation differs from HRA')

    roles = [ALIASES.get(s, s) for s in meta['speakers']]
    channels = len(roles)
    references = (path.parent / 'reference').glob(f'{path.stem}_*.wav')
    waves = {p.stem.rsplit('_', 1)[1]: p for p in references}
    layout = WAV_ORDER[len(waves)]
    frames = units * block
    if (sorted(roles) != sorted(waves) or len(raw) != frames * channels * 4 or
            (meta['sample_rate'], meta['frames'], meta['channels'], meta['access_units']) !=
            (rate, frames, channels, units) or delay + length > frames):
        raise AssertionError(f'{path} incompatible decoded presentation {meta}')

    lossless = profile in ('hd_ma', 'native_xll_core', 'native_xll_bed')
    if meta['backend_profile'] != profile or (not lossless and meta['fallback_units']):
        raise AssertionError(f'{path} unexpected profile {meta["backend_profile"]}')
    pcm = list(struct.iter_unpack(f'<{channels}f', raw))
    scores = []
    for i, role in enumerate(roles):
        rms = compare_wave(waves[role], pcm, i, rate, delay, length, lossless)
        scores.append(f'{role}={rms:.3f}')
    match = 'exact' if lossless else 'RMS (LSB) ' + ' '.join(scores)
    comparison = ''
    if ffmpeg and native and not lossless:
        args = [ffmpeg, '-nostdin', '-v', 'error', '-xerror']
        cmd = ['-f', 'dts', '-i', '-', '-f', 'f32le', '-']
        fixed = subprocess.check_output([*args, '-flags', '+bitexact', *cmd], input=stream)
        # The 48 kHz Core and ES LFE use D.8. The 96/24 reader uses
        # fixed 64x interpolation followed by the two-phase 2x filter.
        if profile == 'native_es':
            lfe = subprocess.check_output([*args, '-cpuflags', '0', *cmd], input=stream)
        else:
            lfe = fixed
        if len(raw) != len(fixed) or len(raw) != len(lfe):
            raise AssertionError(f'{path}: extension reference length mismatch')
        fmt = f'<{channels}f'
        for t, (actual, ref, low) in enumerate(zip(pcm, struct.iter_unpack(fmt, fixed), struct.iter_unpack(fmt, lfe))):
            for i, role in enumerate(roles):
                reference = (low if role == 'LFE' else ref)[layout.index(role)]
                tolerance = 2 if role == 'LFE' and profile == 'native_es' else 0
                if not abs(actual[i] - reference) * 2**23 <= tolerance:
                    raise AssertionError(f'{path}: {role} extension mismatch at sample {t}')
        comparison = ', extension reference matched'
    elif ffmpeg and not native:
        reference = subprocess.check_output([
            ffmpeg, '-v', 'error', '-nostdin', '-xerror', '-cpuflags', '0',
            '-f', 'dts', '-i', 'pipe:0', '-f', 'f32le', 'pipe:1'], input=stream)
        order = [layout.index(role) for role in roles]
        word = struct.Struct(f'<{channels}I')
        reordered = b''.join(word.pack(*(row[i] for i in order)) for row in word.iter_unpack(reference))
        if raw != reordered:
            raise AssertionError(f'{path} FFmpeg f32le differs after speaker reordering')
        comparison = ', FFmpeg exact'
    print(f'{path.stem} {meta["backend_profile"]} {rate} Hz {channels} ch '
          f'{length} frames after {delay} delay, fallback {meta["fallback_units"]}, {match}{comparison}')
    if native:
        return int(has_core), channels * length if lossless else 0, int(not lossless)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--ffmpeg')
    parser.add_argument('--native', action='store_true', help='verify native Core, XCh, X96, HRA and XLL streams')
    args = parser.parse_args()
    paths = sorted(args.directory.glob('*.dtshd'))
    if len(paths) != 19:
        parser.error(f'expected the 19 dcadec samples, found {len(paths)}')
    results = [check(args.tool.resolve(), path, args.ffmpeg, args.native) for path in paths]
    if args.native:
        core_files, lossless_samples, extensions = map(sum, zip(*results))
        if (core_files, lossless_samples, extensions) != (18, 227328, 8):
            raise AssertionError(f'unexpected coverage: {core_files} Core, {lossless_samples} XLL, {extensions} extended')
        print(f'{core_files} Core streams, {extensions} extensions, {lossless_samples} independent WAV samples exact')
        if args.ffmpeg:
            for path in paths:
                if 'xxch' in path.stem:
                    check_xxch_positions(args.tool.resolve(), path, args.ffmpeg)

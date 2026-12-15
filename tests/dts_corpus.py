# SPDX-License-Identifier: Apache-2.0
"""Check the public-domain foo86/dcadec-samples corpus at 8665d5718888f2b9192516f86014cc3642ed653a.

python3 -B tests/dts_corpus.py build/ooa_streams /path/to/dcadec-samples [--ffmpeg ffmpeg]
python3 -B tests/dts_corpus.py build-core/ooa_streams /path/to/dcadec-samples --native --ffmpeg ffmpeg
The corpus and optional reference executable must already be available locally.
"""

import argparse
import math
import struct
import subprocess
import wave
from pathlib import Path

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
        if profile != 'hd_ma' or rate != 48000 or (has_core and stream[10] & 16):
            return int(has_core), 0
        mode = 'dts-xll-core' if has_core else 'dts-xll'
        profile = 'native_xll_core' if has_core else 'native_xll_bed'
    raw, meta = worker(tool, mode, stream, 'decode')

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

    lossless = native or profile == 'hd_ma'
    if meta['backend_profile'] != profile or (not lossless and meta['fallback_units']):
        raise AssertionError(f'{path} unexpected profile {meta["backend_profile"]}')
    pcm = list(struct.iter_unpack(f'<{channels}f', raw))
    scores = []
    for i, role in enumerate(roles):
        rms = compare_wave(waves[role], pcm, i, rate, delay, length, lossless)
        scores.append(f'{role}={rms:.3f}')
    match = 'exact' if lossless else 'RMS (LSB) ' + ' '.join(scores)
    comparison = ''
    if ffmpeg and not native:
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
        return int(has_core), channels * length


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--ffmpeg')
    parser.add_argument('--native', action='store_true', help='verify the native Core and single-band XLL subset')
    args = parser.parse_args()
    paths = sorted(args.directory.glob('*.dtshd'))
    if len(paths) != 19:
        parser.error(f'expected the 19 dcadec samples, found {len(paths)}')
    results = [check(args.tool.resolve(), path, args.ffmpeg, args.native) for path in paths]
    if args.native:
        core_files, lossless_samples = map(sum, zip(*results))
        if (core_files, lossless_samples) != (18, 57344):
            raise AssertionError(f'unexpected native coverage: {core_files} Core, {lossless_samples} XLL samples')
        print(f'{core_files} Core streams, {lossless_samples} independent lossless WAV samples exact')

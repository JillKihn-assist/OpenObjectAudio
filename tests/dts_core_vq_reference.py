# SPDX-License-Identifier: Apache-2.0
"""Check all DTS Core ADPCM and high-frequency VQ addresses against integer FFmpeg."""

import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
from typing import NamedTuple, Optional


class Band(NamedTuple):
    predictor: Optional[int] = None
    scale: int = 0
    samples: tuple = ()
    hf: Optional[int] = None


def frame(subframes, history=0, copy=0, join_surround=False):
    """Encode 48 kHz normal frames. Each subframe holds (nSSC, channels of bands)."""
    # TS 102 114 Tables 5-1 and 5-21. Channel geometry is fixed within a frame.
    first = subframes[0][1]
    channels = len(first)
    mode = {1: 0, 5: 9}[channels]
    blocks = sum(nssc * 8 for nssc, _ in subframes)
    size = blocks * (32 if channels == 1 else 64)
    rate = 10 if channels == 1 else 15
    bits = f'{0x7ffe8001:032b}1111110{blocks-1:07b}{size-1:014b}{mode:06b}{13:04b}{rate:05b}'
    bits += '0' * 12 + f'{history}1{7:04b}{copy:02b}{6:03b}' + '0' * 6
    bits += f'{len(subframes)-1:04b}{channels-1:03b}'
    bits += ''.join(f'{len(ch)-2:05b}' for ch in first)
    bits += ''.join(f'{sum(b.hf is None for b in ch)-1:05b}' for ch in first)
    # JOINX counts from one. In AMODE 9, SL supplies the top bands of SR.
    bits += '0' * (3 * (channels - 1)) + ('100' if join_surround else '000')
    bits += '00' * channels + '101' * channels + '110' * channels + '1' * (24 * channels)

    for nssc, group in subframes:
        # Table 5-28: PMODE/PVQ, linear ABITS, A4 TMODE=0 and linear scales.
        bands = [b for ch in group for b in ch]
        scalar = [b for b in bands if b.hf is None]
        coded = [b for b in scalar if b.samples]
        bits += f'{nssc-1:02b}000'
        bits += ''.join('1' if b.predictor is not None else '0' for b in bands)
        bits += ''.join(f'{b.predictor:012b}' for b in bands if b.predictor is not None)
        bits += ''.join('00010' if b.samples else '00000' for b in scalar)
        if nssc > 1:
            bits += '0' * len(coded)
        bits += ''.join(f'{b.scale:06b}' for b in bands if b.samples or b.hf is not None)
        if join_surround:
            # JOIN_SHUFF 5, six-bit zero plus the D.3 bias of 64 gives unity.
            bits += '101' + '000000' * (len(group[-2]) - len(group[-1]))
        # Table 5-29: one HFREQ address per subframe and band. ABITS=2
        # packs four residuals at a time into a little-endian base-five integer.
        bits += ''.join(f'{b.hf:010b}' for b in bands if b.hf is not None)
        for start in range(0, 8 * nssc, 8):
            for band in coded:
                for offset in (start, start + 4):
                    code = sum((band.samples[offset + j] + 2) * 5**j for j in range(4))
                    bits += f'{code:010b}'
        bits += '1' * 16
    return int(bits.ljust(size * 8, '0'), 2).to_bytes(size, 'big')


def adpcm():
    # C.3.3: a pulse with no prior prediction excites all four taps.
    for start in range(0, 4096, 8):
        low = [Band(i, 46, (1,) + (0,) * 7) for i in range(start, start + 8)]
        yield f'PVQ {start}..{start+7}', frame([(1, [low]), (1, [[Band()] * 8])])
    yield 'tail', frame([(2, [[Band()] * 8])])


def high_frequency():
    # §5.6: four subsubframes consume all 32 samples of every HFREQ vector.
    for start in range(0, 1024, 8):
        high = [Band(scale=46, hf=i) for i in range(start, start + 8)]
        yield f'HFREQ {start}..{start+7}', frame([(4, [[Band()] * 24 + high])])
    yield 'tail', frame([(4, [[Band()] * 32])])


def mixed():
    # AMODE 9 carries C, L, R, SL, SR. Vary the VQ boundary per channel.
    def channels(nssc, phase, joined):
        group = []
        for ch, split in enumerate((1, 2, 7, 30, 31)):
            # SR initially copies SL bands 30 and 31. Its own predictor
            # takes over on band 30 in the next frame with HFLAG set.
            if joined and ch == 4:
                group.append([Band()] * 30)
                continue
            bands = [Band()] * split
            samples = tuple((t + phase + ch) % 5 - 2 for t in range(8 * nssc))
            bands[-1] = Band(phase * 107 + ch, 45 + ch, samples)
            bands += [Band(127 if ch == 1 else None, 42 + ch, hf=(phase * 223 + i + ch) % 1024)
                      for i in range(1 + ch % 2)]
            group.append(bands)
        return group

    for i, counts in enumerate(((4,), (1, 3), (2, 1, 1), (3, 1))):
        joined = i == 0
        parts = [(nssc, channels(nssc, 4 * i + j, joined)) for j, nssc in enumerate(counts)]
        yield f'mixed {counts}', frame(parts, history=i % 2, copy=i, join_surround=joined)
    yield 'tail', frame([(4, [[Band()] * 32] * 5)])


def transitions():
    # §5.4.2: HFLAG controls prediction, CHIST signals copy history.
    # Feed the four last scalar values into a predictor with no residual bits.
    seed = Band(None, 50, (0,) * 12 + (1, 2, -1, -2))
    continuation = Band(4095)
    for copy in range(4):
        for history in (0, 1):
            yield 'seed', frame([(2, [[seed, Band()]])])
            yield f'HFLAG={history} CHIST={copy}', frame([(2, [[continuation, Band()]])], history, copy)
            yield 'tail', frame([(2, [[Band(), Band()]])])

    def top(band):
        return frame([(2, [[Band()] * 31 + [band]])], history=1)

    # Move the same band across the VQ split, disable it and bring it back.
    yield 'high band seed', top(Band(scale=48, hf=1023))
    yield 'high to scalar', top(Band(37))
    yield 'scalar to high', top(Band(3, 49, hf=24))
    yield 'band inactive', frame([(2, [[Band(), Band()]])], history=1)
    yield 'band reactivated', top(Band(37))
    # Drive the predictor into clipping and retain its history in HFREQ.
    yield 'high amplitude scalar', top(Band(0, 59, (1, 2, -1, -2) * 4))
    yield 'high amplitude HFREQ', top(Band(0, 60, hf=0))
    yield 'tail', frame([(2, [[Band()] * 32])])


def compare(tool, ffmpeg, vectors, samples, speakers):
    labels, frames = zip(*vectors())
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / f'{vectors.__name__}.dts'
        dst = Path(tmp) / 'native.f32le'
        src.write_bytes(b''.join(frames))
        info = json.loads(subprocess.check_output([tool, 'decode', 'dts-core', src, dst]))
        actual = dst.read_bytes()
        reference = subprocess.check_output([
            ffmpeg, '-v', 'error', '-xerror', '-flags', '+bitexact', '-f', 'dts', '-i', src,
            '-f', 's32le', '-'])

    channels = len(speakers)
    count = samples * len(frames) * channels
    if info['backend_profile'] != 'native_core' or info['speakers'] != speakers:
        raise AssertionError(f'unexpected Core presentation {info}')
    if len(actual) != count * 4 or len(reference) != count * 4:
        raise AssertionError(f'expected {count} samples, got {len(actual)//4} and {len(reference)//4}')
    for index, ((value,), (expected,)) in enumerate(zip(struct.iter_unpack('<f', actual),
                                                        struct.iter_unpack('<i', reference))):
        if value != expected / 2**31:
            au, offset = divmod(index // channels, samples)
            speaker = speakers[index % channels]
            raise AssertionError(f'{labels[au]} AU {au} {speaker} sample {offset}: '
                                 f'{value * 2**23} vs {expected / 256} Q23')
    print(f'DTS Core {vectors.__name__}: {count} samples exact')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    tool = args.tool.resolve()
    compare(tool, args.ffmpeg, adpcm, 512, ['FC'])
    compare(tool, args.ffmpeg, high_frequency, 1024, ['FC'])
    compare(tool, args.ffmpeg, mixed, 1024, ['FL', 'FR', 'FC', 'Ls', 'Rs'])
    compare(tool, args.ffmpeg, transitions, 512, ['FC'])

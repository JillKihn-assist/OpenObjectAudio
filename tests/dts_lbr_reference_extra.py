# SPDX-License-Identifier: Apache-2.0
"""DTS Express cross-frame tonal envelopes, embedded stereo and partial-mono gain groups."""
import argparse
from array import array
import math
from pathlib import Path
import subprocess
import sys
import tempfile

from dts_express import run, wrap
from dts_lbr_short_grid import SILENCE, envelope, reference, stream
from fixtures.dts_lbr_residual import chunk, le

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_audio import FloatWave  # noqa: E402

RATES = {8000: 0, 12000: 10, 16000: 1, 22050: 5, 24000: 11, 32000: 2, 44100: 6, 48000: 12}
STEREO = ['FL', 'FR']
BED = ['FL', 'FR', 'FC', 'Ls', 'Rs']
SURROUND = ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']


def planes(raw, count):
    values = array('f', raw)
    if sys.byteorder == 'big':
        values.byteswap()
    return [values[ch::count] for ch in range(count)]


def decode(tool, ffmpeg, data, rate, speakers, frames, mode='dts-express'):
    info, pcm = run(tool, data, mode)
    count = len(speakers)
    profile = 'native_express_stereo' if mode == 'dts-express-stereo' else 'native_express'
    assert info['backend_profile'] == profile and not info['fallback_units'], info
    assert info['access_units'] == len(data) // 4096, info
    assert info['speakers'] == speakers and info['channels'] == count, info
    assert info['sample_rate'] == rate and info['frames'] == frames, info
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / 'reference.wav'
        subprocess.run([ffmpeg, '-v', 'error', '-xerror', '-nostdin', '-f', 'dts', '-i', 'pipe:0',
                        '-c:a', 'pcm_f32le', path], input=data, check=True)
        with FloatWave(path) as wave:
            assert (wave.sample_rate, wave.channels, wave.frames) == (rate, count, frames)
            # Plain stereo WAVE may omit the mask. The other two layouts use side surrounds.
            assert wave.channel_mask in {2: (None, 3), 5: (0x607,), 6: (0x60f,)}[count]
            return pcm, planes(pcm, count), planes(wave.read(frames), count)


def snr(actual, expected):
    assert len(actual) == len(expected)
    power = sum(y * y for y in expected)
    error = sum((x - y) ** 2 for x, y in zip(actual, expected))
    assert power > 0
    return 10 * math.log10(power / error) if error else math.inf


def tones(au, embedded, split):
    # Table 9-17. One tone in the last slot of each group, longest first.
    # Frequencies 65, 49, 33, 21 and 13 all have fractional-bin offsets.
    if au >= 8:
        return b''  # Keep decoding two AUs of envelopes and one AU of silence.
    skip = ('011010', '1010', '10', '1', '1')
    step = ('0100010110', '001101011', '01011011', '01001101', '01111101')
    phase = ('01', '00', '1000', '1011', '101010', '10100', '1001', '11')
    scales = ''.join(le(37 + (au + i) % 3, 6) for i in range(6))
    groups = []
    for group in range(5):
        # Rotate the primary among the original five channels. The embedded
        # pair receives only secondary contributions with dAmp=1 and all dPh.
        lead = 2 + (au + group) % 5
        first = 0 if embedded else 2
        bits = skip[group] * (2**group - 1) + step[group]
        bits += le(lead - first, 3) + '000' + le((2 * au + group) % 8, 3)
        for ch in range(first, 7):
            if ch != lead:
                bits += '100' + phase[(au + 2 * ch + group) % 8]
        groups.append(bits + skip[group])
    if split:
        return chunk(14, scales) + b''.join(chunk(21 - i, g) for i, g in enumerate(groups))
    return chunk(22, scales + ''.join(groups))


def tonal_stream(rate, embedded, split=False):
    ecs = chunk(11, '0' * 14) if embedded else b''
    data = b''
    for au in range(11):
        bass = b''
        if rate == 48000:
            # Alternate the 16-bit sign-magnitude predictor at every AU boundary.
            period = (4, 3, 3, 4, 3, 3, 12, 11, 11, 12, 11, 11, 4, 3, 12, 11)
            bass = chunk(10, le(4096 | ((au % 2) << 15), 16) + le(52, 8)
                         + ''.join(le(code, 4) for code in period) * 4)
        data += wrap(ecs + bass + tones(au, embedded, split), groups=15 if bass else 7,
                     flags=0x34 if embedded else 0x14, depth=16, bitrate=448000,
                     sample_code=RATES[rate], init=1 if au % 3 else 2)
    return data


def cross_frame(tool, ffmpeg):
    for rate in RATES:
        size = 1024 if rate < 16000 else 2048 if rate < 32000 else 4096
        bed = SURROUND if rate == 48000 else BED
        direct = tonal_stream(rate, False)
        mix = tonal_stream(rate, True)
        original = run(tool, mix)[1]
        for data, mode, speakers in ((direct, 'dts-express', bed), (mix, 'dts-express-stereo', STEREO)):
            pcm, actual, other = decode(tool, ffmpeg, data, rate, speakers, 11 * size, mode)
            if speakers == bed:
                assert original == pcm
            assert run(tool, tonal_stream(rate, speakers == STEREO, split=True), mode)[1] == pcm
            scores = [snr(x, y) for x, y in zip(actual, other)]
            threshold = {1024: 31, 2048: 37, 4096: 44}[size]
            assert all(s >= threshold for s in scores), (rate, speakers, scores)
            if 'LFE' in speakers:
                assert scores[speakers.index('LFE')] > 54
            for role, plane in zip(speakers, actual):
                if role != 'LFE':
                    assert any(plane[9 * size:10 * size]) and not any(plane[10 * size:])
            print(f'{rate} Hz {mode}: {len(pcm) // 4} samples, SNR {min(scores):.2f}..{max(scores):.2f} dB')


def balance_stream(rate, band):
    # Eight coded bands at quarter bandwidth. Only the primary carries
    # bands 4..7. The two groups use opposite L/R codes (0,6) and (6,0).
    low_channels = 2 if rate == 32000 else 1
    mask = '0' * 8
    grid = envelope(46) * (2 * low_channels + 2) + '11' * 4
    grid += '0' * 8 + '01' * 4 + '001100010' * 8 + '01' * 4
    high = le(0x90, 8) + le(8, 4) * 64 + (mask + SILENCE * 2) * 2 + envelope(46) * 4 + '0' * 16

    def samples(b):
        pulse = '1' + '0' * 80 + '11' + '0' * 47
        return '1' * 8 + mask + (pulse if b == band else SILENCE)

    first = le(8, 4) * 16 + (mask + SILENCE * low_channels) * 2 + '0' * 8 + samples(4) + samples(5)
    second = le(6, 3) + samples(6) + le(7, 3) + samples(7)
    return stream(rate, 2, 8, (grid, high, first, second), repeats=3, bitrate=64000)


def partial_mono(tool, ffmpeg):
    for band in (5, 6):
        pulse = reference([(80, 0, 46)] * (band - 2) + [(80, 1, 46)], 8, repeats=3)
        boosted = [x * 2**1.25 for x in pulse]
        groups = ((pulse, boosted), (boosted, pulse))
        for rate in (32000, 44100, 48000):
            _, actual, other = decode(tool, ffmpeg, balance_stream(rate, band), rate, STEREO, 3 * 4096)
            # Table 9-23 starts groups at band 2. FFmpeg 9.1 starts at the
            # 2 kHz split (band 4 at 32 kHz). Verify each with direct transforms.
            native_group = (band - 2) // 4
            external_group = (band - (4000 * 32 // rate)) // 4
            for ch in range(2):
                native_score = snr(actual[ch], groups[native_group][ch])
                external_score = snr(other[ch], groups[external_group][ch])
                assert native_score > 110, ('native', rate, band, ch, native_score)
                assert external_score > 40, ('ffmpeg', rate, band, ch, external_score)
            scores = [snr(x, y) for x, y in zip(actual, other)]
            print(f'{rate} Hz band {band}: OOA/FFmpeg SNR {scores[0]:.2f}, {scores[1]:.2f} dB')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    cross_frame(args.tool, args.ffmpeg)
    partial_mono(args.tool, args.ffmpeg)

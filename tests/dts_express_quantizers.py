# SPDX-License-Identifier: Apache-2.0
"""Measure DTS Express quantizer selection from mono PCM (requires NumPy)."""
import argparse
import subprocess

import numpy as np

from dts_express import run, wrap
from fixtures.dts_lbr_residual import chunk, le


RATES = {8000: 0, 12000: 10, 16000: 1, 22050: 5, 24000: 11, 32000: 2, 44100: 6, 48000: 12}
# Table 9-24 specifies the peak slot. The other ranks are measured from
# FFmpeg 9.1 responses. Each digit indexes the original, unmodified levels.
RANKS = ('01234567', '10234567', '31024567', '12304567',
         '12530467', '12253046', '12265304', '12265403')
# Difference between the marked sample and its baseline (Tables 9-45..50).
STEPS = np.array([0, 0.94, 0.645, 0.875, 1.0, 1.4])


def levels(rate, bands, profile):
    slope, level = profile >> 6, (profile >> 3) & 7
    base = []
    for band in range(bands):
        f = 12 * band * rate // (1000 * bands)
        snr = 18000 // (f + 100 + 40 * slope) + 20 * level
        base.append(1 + sum(snr > t for t in (95, 140, 180, 230)))
    return [base[int(i)] for i in RANKS[profile & 7]] + base[8:]


def samples(level, mark):
    # Directly packed groups share a centre digit. Change one digit without
    # touching its neighbours, including groups crossing subframe boundaries.
    if level in (2, 3):
        base, group, width = (3, 5, 8) if level == 2 else (5, 3, 7)
        centre = (base**group - 1) // 2
        words = [le(centre, width)] * ((128 + group - 1) // group)
        if mark is not None:
            offset, digit = divmod(mark, group)
            words[offset] = le(centre + (base // 2) * base**(group - digit - 1), width)
    else:
        low, high = {1: ('0', '1'), 4: ('11', '001110'), 5: ('1110', '1111')}[level]
        words = [low] * 128
        if mark is not None:
            words[mark] = high
    return '0' + ''.join(words)


def unit(rate, profile, q, order, marked):
    bands = len(order)
    data = [samples(q[slot], 32 + 4 * (band % 8) if band in marked else None)
            for slot, band in enumerate(order)]
    # Grid 1 envelope 22, 40, 46, ..., 46. Explicit final delta for the
    # second band of the high-resolution chunk (Tables 9-18 and 9-59).
    prefix = '0011111010' + '0' + '1110101000100' + '0' + '0110010' + '0001' * 4
    scale = prefix + '0001'
    grid = scale * {8: 4, 16: 6, 32: 9}[bands] + '11' * (bands - 4)
    high = le(profile, 8) + le(8, 4) * 32 + data[0] + data[1] + scale
    high += prefix + '0' + '1110101000111' + '111' + '0' * 8
    ts1 = le(8, 4) * 8 + data[2] + data[3] + '0' * 8 + '1' * 8 + data[4] + '1' * 8 + data[5]
    ts2 = '0' * {8: 0, 16: 8, 32: 16}[bands]
    for slot in range(6, bands):
        ts2 += le(order[slot], bands.bit_length() - 1)
        if slot < 12:
            ts2 += '1' * 8
        elif slot == 12:
            ts2 += '1' * (8 * (bands - 12))
        ts2 += data[slot]
    payload = chunk(48, grid) + chunk(64, high) + chunk(80, ts1) + chunk(96, ts2)
    return wrap(payload, groups=1, sample_code=RATES[rate])


def measure(pcm, calibration_steps, expected, label):
    # Calibrate one isolated pulse per physical band for this decoder. Keep
    # the central window around the marks clear of frame overlap and tails.
    bands = len(calibration_steps)
    frames = np.frombuffer(pcm, '<f4').reshape(bands + 2 * len(expected), 128 * bands)
    centre = frames[:, 16 * bands:96 * bands].astype(float)
    basis = centre[:bands] / calibration_steps[:, None]
    pulses = centre[bands::2] - centre[bands + 1::2]
    gains = np.linalg.lstsq(basis.T, pulses.T, rcond=None)[0].T
    # The closest two steps differ by 0.06. Also bound unexplained PCM,
    # which can reveal a timing error outside the calibrated pulse shapes.
    np.testing.assert_allclose(gains, expected, rtol=0, atol=0.001, err_msg=label)
    np.testing.assert_allclose(pulses, expected @ basis, rtol=0, atol=1e-6, err_msg=label)
    return pulses


def check(tool, ffmpeg):
    slots = 0
    worst_ratio = 0.0
    for rate in RATES:
        bands = 8 if rate < 16000 else 16 if rate < 32000 else 32
        identity = list(range(bands))
        q = np.array([levels(rate, bands, p) for p in range(256)])
        calibration = b''.join(unit(rate, 0xe0, q[0xe0], identity, (b,)) for b in identity)
        calibration_steps = STEPS[q[0xe0]]
        for order in (identity, identity[:6] + identity[6:][::-1]):
            label = f'{rate} Hz, order {order}'
            stream = calibration + b''.join(unit(rate, p, row, order, marked)
                                             for p, row in enumerate(q) for marked in (identity, ()))
            # The coded slot selects the quantizer. The index selects the output band.
            expected = STEPS[q[:, np.argsort(order)]]
            info, pcm = run(tool, stream)
            if info['sample_rate'] != rate or info['backend_profile'] != 'native_express' or info['fallback_units']:
                raise AssertionError(info)
            native = measure(pcm, calibration_steps, expected, label)
            if ffmpeg:
                raw = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-nostdin', '-f', 'dts',
                                               '-i', '-', '-f', 'f32le', '-'], input=stream)
                reference = measure(raw, calibration_steps, expected, 'FFmpeg ' + label)
                ratio = np.sum((native - reference)**2, axis=1) / np.sum(reference**2, axis=1)
                if ratio.max() > 1e-3:
                    raise AssertionError(f'{label}, profile {ratio.argmax():#04x}: differential pulse SNR below 30 dB')
                worst_ratio = max(worst_ratio, ratio.max())
            slots += expected.size
    if slots != 81920:
        raise AssertionError(f'expected 81920 quantizer slots, measured {slots}')
    print(f'{slots} quantizer slots passed over {len(RATES)} rates, 256 profiles and two band orders')
    if ffmpeg:
        snr = -10 * np.log10(worst_ratio) if worst_ratio else np.inf
        print(f'Minimum differential pulse SNR against FFmpeg {snr:.2f} dB')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', help='ooa_streams executable')
    parser.add_argument('--ffmpeg', help='also measure this FFmpeg executable and compare pulse responses')
    args = parser.parse_args()
    check(args.tool, args.ffmpeg)

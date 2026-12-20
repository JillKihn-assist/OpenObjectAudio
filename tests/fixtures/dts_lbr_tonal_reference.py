# SPDX-License-Identifier: Apache-2.0
"""DTS Express tonal PCM by direct IMDCT. NumPy and a local TS 102 114 V1.6.1 PDF."""
import re
import subprocess

import numpy as np

from dts_express import tonal, wrap
from extract_dts_tables import PDF_SHA256, indexed_rows
from extract_etsi_tables import checked


def read_tables(pdf):
    # The generic indexed-row reader accepts the parallel columns of 9-41,
    # 9-42 and 9-51. No generated decoder headers or tables enter the test.
    data = checked(pdf.read_bytes(), PDF_SHA256, pdf)
    text = subprocess.check_output(['pdftotext', '-layout', '-f', '191', '-l', '196', '-enc', 'UTF-8', '-', '-'],
                                   input=data).decode().replace(',', '.')
    sections = re.split(r'(?=^9\.9\.\d+\s)', text, flags=re.M)

    def table(section, count, width=2, first=0):
        rows = indexed_rows(sections[section], f'9.9.{section}', width, count, first)
        return np.asarray(rows, dtype=float).squeeze()

    return table(1, 47), table(2, 64), table(3, 32, 12), table(6, 128, first=1)


def events(embedded):
    # Known instructions of dts_lbr_reference_extra.tones(), in output order.
    # Coded channels 0,1 are the optional mix. The centre is carried last.
    for frame in range(8):
        for k, frequency in enumerate((65, 49, 33, 21, 13)):
            leader = 2 + (frame + k) % 5
            # The first two events use scale factor index 0, the others index 1.
            level = 39 + (frame + int(k >= 2)) % 3
            for output, ch in enumerate((0, 1) if embedded else (2, 3, 6, 4, 5)):
                phase = 2 * frame + k
                if ch != leader:
                    phase -= frame + 2 * ch + k
                yield output, frame, 4 - k, 2**k - 1, frequency, level - (ch != leader), phase % 8


def inverse(tables, n, tones, channels, frames, amplitude):
    # Tables 9-13 and 9-42..43. Schedule each complete envelope on one
    # continuous timeline, including both tails across the AU boundaries.
    _, envelope, correction, _ = tables
    spectrum = np.zeros((channels, frames * 32, n))
    for ch, frame, group, slot, frequency, level, phase in tones:
        hop = 2**(group + 1)
        centre, remainder = divmod(frequency, hop)
        delta = remainder * 32 // hop
        i = np.arange(1, 2 * hop)
        blocks = 32 * frame + 22 + slot * hop + i - 1
        gain = amplitude[level] * envelope[i * 32 // hop - 1]

        # §9.6.2.3.3, with a cosine IMDCT and eight phase codes per turn.
        # Use the phase at the envelope peak and evaluate every block
        # independently, including those before the peak.
        shift = (-32, 96, -96, 32, 96, -32, 32, -96)[2 * (centre % 4) + frequency % 2]
        rotation = 256 - 4 * (delta + 32 * (centre % 2))
        angle = (128 - 32 * phase + shift + (i - hop) * rotation) * np.pi / 128
        for j, value in enumerate(correction[delta], -5):
            # In the half-bin cosine basis, lines -1, -2, ... equal 0, 1, ...
            line = int(abs(centre + j + 0.5))
            spectrum[ch, blocks, line] += gain * value * np.cos(angle + j * np.pi / 2)
    basis = np.cos(np.pi / n * np.outer(np.arange(n) + 0.5, np.arange(2 * n) + 0.5 + n / 2))
    return (spectrum @ basis) * 2**-25


def overlap(blocks, window):
    n = len(window)
    pcm = blocks[:, :, :n] * window
    pcm[:, 1:] += blocks[:, :-1, n:] * window[::-1]
    return pcm.reshape(len(pcm), -1)


def synthesis_window(tables, n):
    if n == 128:
        return tables[3]  # Table 9-51
    # For shorter clocks use the library's declared half-sample convention.
    u = np.sin(np.pi * (np.arange(n) + 0.5) / (2 * n)) ** 2
    return np.sqrt(10 * u**3 - 15 * u**4 + 6 * u**5)


# Diagnostic model for the levels exercised here (38..41).
EXPONENTIAL = 2 ** (np.arange(47) / 2 - 1.75)


def measure_window(ffmpeg, code, n, tables):
    # Diagnostic only. Repeat a separate mono tone at frequency 64, then
    # drain it. Each mirrored pair gives two observations of the same
    # window coefficient, from the head and previous tail respectively.
    def au(payload):
        return wrap(payload, groups=1, sample_code=code, depth=16)

    data = au(tonal(1)) * 4 + au(b'') * 3
    raw = subprocess.check_output([ffmpeg, '-v', 'error', '-xerror', '-nostdin', '-f', 'dts', '-i', '-',
                                   '-f', 'f32le', '-'], input=data)
    mono = np.frombuffer(raw, '<f4').reshape(7 * 32, n)
    tones = [(0, frame, 4, 0, 64, 39, 0) for frame in range(4)]
    blocks = inverse(tables, n, tones, 1, 7, EXPONENTIAL)[0]
    # IMDCT symmetry cancels the other coefficient in the dot product.
    a = blocks[:, :n]
    b = np.zeros_like(a)
    b[1:] = blocks[:-1, n:][:, ::-1]
    return (a * mono + b * mono[:, ::-1]).sum(axis=0) / (a**2 + b**2).sum(axis=0)


def check_tones(tables, measured, n, embedded, actual, other):
    count = 2 if embedded else 5

    def scores(observed, expected):
        delta = np.asarray(observed) - expected
        return 10 * np.log10((expected**2).sum(axis=1) / (delta**2).sum(axis=1))

    # Normative amplitude table, separate from the FFmpeg diagnostic.
    blocks = inverse(tables, n, events(embedded), count, 11, tables[0])
    direct = scores(actual, overlap(blocks, synthesis_window(tables, n)))
    assert np.all(direct > 130), (n, embedded, direct)

    # Independent-process diagnosis. A logarithmic amplitude law and the
    # mono measurement predict the multichannel output without fitting it.
    blocks = inverse(tables, n, events(embedded), count, 11, EXPONENTIAL)
    external = scores(other, overlap(blocks, measured))
    print(f'  {count * 11 * 32 * n} tonal samples, minimum direct SNR {direct.min():.2f} dB, '
          f'FFmpeg diagnostic {external.min():.2f} dB')

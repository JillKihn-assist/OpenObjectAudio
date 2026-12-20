# SPDX-License-Identifier: Apache-2.0
"""Self-authored MPEG-H stereo spectra and direct synthesis reference."""
import math
import struct

N = 1024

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


def bits(data):
    return ''.join(f'{v:08b}' for v in data)


def align(value):
    return int(value + '0' * (-len(value) % 8), 2).to_bytes((len(value) + 7) // 8, 'big')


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

# SPDX-License-Identifier: Apache-2.0
"""Self-authored MPEG-H sine-window AUs and a direct sine/KBD reference."""
from functools import lru_cache
from itertools import accumulate
import math

from .mpegh_fd import N
from .mpegh_history import BOUNDARIES as SEED_OFFSETS, HISTORY


# Each AU has a payload, bit offsets (left gain, right gain, alignment),
# synthesis window and L/R spectra. The transitions are specified directly
# so the reference never has to recover them from a bitstream or past state.
# A term is (window * transform size + bin, signed coefficient, scale).
LONG_STOP = ([(0, 1, 162), (2, 3, 162), (17, 1, 162), (19, -2, 162)],
             [(1, 2, 164), (3, -4, 164), (16, 1, 164), (18, 2, 164)])
FOLLOWING = ('080e2900028b45973a8c0e85be43fa', (18, 70, 120), 'long',
             ([(0, 4, 164), (2, 2, 164), (7, 3, 164)], [(0, 1, 163), (2, -2, 163), (11, 7, 163)]))
MID = [(0, 1, 151), (130, 3, 150), (257, 1, 147), (386, -4, 148),
       (512, -2, 150), (643, 4, 149), (770, 1, 151), (896, 2, 151), (1023, 1, 147)]
SIDE = [(2, 2, 154), (129, 4, 153), (257, 2, 152), (384, 1, 153),
        (514, 1, 154), (642, -1, 150), (769, -2, 151), (898, 3, 151), (1023, 2, 149)]
MID_ONLY = [(0, 7, 143), (129, 8, 143), (257, 4, 143), (386, -3, 144),
            (513, 2, 144), (643, 1, 144), (768, -3, 144), (896, -12, 144)]

UNITS = (
    (HISTORY[0][0], SEED_OFFSETS[0], 'long', HISTORY[0][1]),
    # At the long-to-short boundary, context indices 0 and 8 carry nonzero pairs.
    ('0a1629003a79fae3f58d44000ed0d044b980', (18, 79, 139), 'start',
     ([(0, -2, 164), (16, 4, 164), (18, 3, 164)], [(1, 3, 162), (4, 1, 162), (17, -5, 162)])),
    # Groups 2+1+3+2, two bands, M/S masks 10, 01, 10, 11. Neither side resets.
    ('0c29b66d384bbbddc7610e3de47917619e93fc65cdf461258baaacab7f91edfded35b1206a6dc11279de599737e8',
     (31, 186, 366), 'short',
     ([(0, 1, 156), (129, 2, 156), (261, -3, 151), (384, -2, 149), (518, 2, 152), (647, 1, 152),
       (768, 3, 150), (897, -4, 150), (386, -1, 151), (641, -2, 151), (773, 2, 152), (896, 3, 154)],
      [(0, 1, 156), (129, 2, 156), (261, -3, 151), (384, -2, 149), (768, 3, 150), (897, -4, 150),
       (5, -2, 148), (134, 3, 148), (256, 1, 149), (386, 1, 151), (516, -4, 153), (641, 2, 151),
       (773, -2, 152), (896, -3, 154)])),
    # Eight groups of 14 bands, reset left only. M/S in band 0 of each
    # group and also in the last band of group 7, at mask index 111.
    ('0ce01600080020008002000800200080052e000200034000a0006000200030000000'
     'e2d87ea4321b2bd4e56c0be9b1a0bb5b95d856ec3e49c8d1ff111cd3400020002000'
     '280014000e000140000005bced3e003021578ddf1d4a5cc805713ae2affb1e',
     (135, 491, 792), 'short', (MID + SIDE, MID + [(k, -q, s) for k, q, s in SIDE])),
    ('0e16288030620e8a1f29000212019374d8', (18, 74, 134), 'stop', LONG_STOP),
    FOLLOWING,
    # An independent long start keeps the previous synthesis tail.
    ('8a16290035f853799a88017d76efc8f460', (18, 70, 133), 'start',
     ([(0, -2, 164), (16, 4, 164), (18, 3, 164)], [(1, 3, 162), (4, 2, 162), (17, -5, 162)])),
    # One group, 14/2 bands, reset right only. ARITH_STOP and the last
    # coefficient pair of a full 128-bin window occur in the same AU.
    ('0cefe21280001a8b7de0e3dfffcda8bff8c30973412f9b941e08fff74b'
     '0029cbf6ca9a1ba73b7f7b2efa94481a9a7b20084ba33bca7197341e', (27, 272, 456), 'short',
     ([(0, 2, 148), (126, 2, 148), (127, -7, 148), (254, -1, 148), (383, 1, 148), (384, -3, 148),
       (518, 2, 148), (647, 1, 148), (895, -3, 148), (896, -4, 148), (1023, 2, 148)],
      [(5, -2, 154), (134, 3, 154), (256, 1, 154), (386, -1, 154),
       (516, -4, 154), (641, -2, 154), (773, 2, 154), (896, 3, 154)])),
    # Sequence code 1 after short and again after stop-start.
    ('0a1629c032f8ffca5000688d33ec', (18, 65, 112), 'stop-start',
     ([(0, 3, 167), (16, -1, 167)], [(2, 4, 160), (3, -2, 160)])),
    ('0a162900103229546014c02e4a', (18, 59, 104), 'stop-start',
     ([(1, -3, 164), (18, 2, 164)], [(0, -1, 163), (16, 2, 163)])),
    # Independent short, groups 3+5, full M/S and zero bands on the side.
    ('8c1de091e284028a09ab737eb8053e9231680ff32500', (27, 162, 174), 'short', (MID_ONLY, MID_ONLY)),
    ('0e1628803ec4d3fff7adbca40008480647901b00', (18, 88, 153), 'stop', LONG_STOP),
    FOLLOWING,
)
FRAMES = tuple(bytes.fromhex(unit[0]) for unit in UNITS)


def spectrum(terms):
    bins = [0.] * N
    for index, q, scale in terms:
        bins[index] += math.copysign(abs(q) ** (4 / 3), q) * 2 ** ((scale - 100) / 4)
    return bins


@lru_cache(None)
def slope(length, kbd):
    if not kbd:
        return [math.sin(math.pi * (t + .5) / (2 * length)) for t in range(length)]
    # Integrate I0(x) = mean(exp(x*cos(theta))) over [0, pi] using 32
    # midpoint nodes. The constant divisor cancels in the KBD ratio.
    nodes = [math.cos(math.pi * (j + .5) / 32) for j in range(32)]
    alpha = 4 if length == N else 6
    weights = []
    for t in range(length + 1):
        x = math.pi * alpha * math.sqrt(1 - (2 * t / length - 1) ** 2)
        weights.append(sum(math.exp(x * c) for c in nodes))
    total = sum(weights)
    return [math.sqrt(v / total) for v in accumulate(weights[:-1])]


def synthesize(blocks):
    """Add every windowed cosine directly to a single sample timeline, L/R by default."""
    short = N // 8
    pad = (N - short) // 2
    width = len(blocks[0][2]) if blocks else 2
    pcm = [[0.] * width for _ in range((len(blocks) + 1) * N)]
    for i, (shape, kbd, pair) in enumerate(blocks):
        prior = blocks[i - 1][1] if i else kbd
        if shape == 'short':
            rise = slope(short, kbd)
            windows = [slope(short, prior) + rise[::-1]] + [rise + rise[::-1]] * 7
        else:
            left = ([0.] * pad + slope(short, prior) + [1.] * pad
                    if shape in ('stop', 'stop-start') else slope(N, prior))
            right = ([0.] * pad + slope(short, kbd) + [1.] * pad
                     if shape in ('start', 'stop-start') else slope(N, kbd))
            windows = [left + right[::-1]]
        n = N // len(windows)
        for ch, bins in enumerate(pair):
            for index, value in enumerate(bins):
                if not value:
                    continue
                w, k = divmod(index, n)
                start = i * N + (N - n) // 2 + w * n
                level = value / (32768 * n)
                for t, weight in enumerate(windows[w]):
                    angle = math.pi / n * (t + .5 + n / 2) * (k + .5)
                    pcm[start + t][ch] += level * math.cos(angle) * weight
    return [tuple(sample) for sample in pcm[:-N]]


def reference(units=UNITS):
    return synthesize([(shape, False, tuple(map(spectrum, pair))) for _, _, shape, pair in units])

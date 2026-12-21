# SPDX-License-Identifier: Apache-2.0
"""Authored CPE prediction bits and a direct cosine/sine projection reference."""
from dataclasses import dataclass
from functools import lru_cache
from itertools import accumulate
import math

from .mpegh_fd import N, align, bits
from .mpegh_history import BOUNDARIES, HISTORY
from .mpegh_tns import predict
from .mpegh_windows import MID, SIDE, UNITS, slope, spectrum, synthesize


# Keep the authored gains, arithmetic contexts, coefficients, signs and FAC.
# Supply the encoded spectra (before the original M/S) for the two short AUs.
LONG = [(code, positions, 'long', pair)
        for (code, pair), positions in zip(HISTORY, BOUNDARIES)]
WINDOWS = list(UNITS[:6])
WINDOWS[2] = (*UNITS[2][:3], (
    [(0, 1, 156), (129, 2, 156), (261, -3, 151), (384, -2, 149),
     (518, 2, 152), (647, 1, 152), (768, 3, 150), (897, -4, 150)],
    [(5, -2, 148), (134, 3, 148), (256, 1, 149), (386, -1, 151),
     (516, -4, 153), (641, -2, 151), (773, 2, 152), (896, 3, 154)]))
WINDOWS[3] = (*UNITS[3][:3], (MID, SIDE))


@dataclass(frozen=True)
class Pair:
    # Encoded prediction fields and expected absolute (first, limit, q)
    # triplets are specified independently. A short bin includes 128*w.
    source: tuple
    fields: str = ''
    regions: tuple = ()
    reverse: bool = False
    previous: bool = False
    kbd: bool = False
    tns: str = ''

    def payload(self):
        code, (left, _, end), shape, _ = self.source
        data = bits(bytes.fromhex(code))
        if not self.fields:
            return data[:end]
        # common_max_sfb follows the shared ICS. Replace the original
        # ms_mask_present and mask up to common_ltpf.
        pos = 19 if shape == 'short' else 14
        mode = pos + 1
        if data[pos] == '0':
            mode += 4 if shape == 'short' else 6
        header = data[:3] + str(int(bool(self.tns))) + data[4:7] + str(int(self.kbd))
        stereo = '11' + self.fields.replace(' ', '') + '0'
        if self.tns:
            # Common filter, one pole, all long bands, forward scan.
            stereo += '1' + str(int(self.tns == 'after')) + '010110001000100010'
        return header + data[8:mode] + stereo + data[left:end]

    def au(self):
        return align(self.payload())


# ISO/IEC 23003-3 §7.7.2.3.2. Each selected pair carries hcod_sf[60-dq].
# Eight short windows, seven prediction bands each. Skip window 4 and
# include the very last band of the last window.
MASK = '0 ' + '1000000 ' * 4 + '0000000 1000000 1000000 1000001 '


def short_regions(values):
    return tuple((128*w, 128*w + 8, q) for w, q in enumerate(values) if q is not None)


REAL = (
    # Frequency deltas +5, -7. The second pair covers only SFB 2.
    Pair(WINDOWS[0], '1 0 0 111010 1111010', ((0, 8, 5), (8, 12, -2))),
    # A hole resets the frequency predictor. The last pair starts at zero.
    Pair(WINDOWS[1], '0 101 1 0 0 1011 11011', ((0, 8, 2), (16, 20, -3)), reverse=True),
    # Time deltas -4,+2,+3,0 over groups of 2,1,3,2 windows.
    Pair(WINDOWS[2], '1 0 0 1 111001 1011 11010 0',
         short_regions((-4, -4, -2, 1, 1, 1, 1, 1))),
    Pair(WINDOWS[3], MASK + '1 0 1 11010 1010 0 1011 111000 1100 1010 11010',
         short_regions((4, 3, 3, 5, None, 4, 2, 1)) + ((992, 1024, 3),), reverse=True),
    Pair(WINDOWS[4], '1 1 0 1 1011 0 111010', ((0, 8, 2), (8, 16, 0), (16, 20, 5)), reverse=True),
    Pair(WINDOWS[5], '1 0 0 1 111001 100', ((0, 8, -2), (8, 12, 1))),
)

COMPLEX = (
    Pair(WINDOWS[0], '1 0 1 1011 11010 111001 1011', ((0, 8, 2+3j), (8, 12, -2+5j))),
    # Change direction. Rebuild the previous downmix from reconstructed L/R.
    Pair(WINDOWS[1], '0 101 1 1 1 1 1010 1011 111010 11011',
         ((0, 8, 1+5j), (16, 20, 5-3j)), reverse=True, previous=True),
    # A transform length change clears the complex deltas. Short windows
    # after the first still use their predecessor's downmix.
    Pair(WINDOWS[2], '1 0 1 0 1 111001 1011 1011 11011 11010 0 0 111000',
         short_regions((-4+2j, -4+2j, -2-1j, 1-1j, 1-1j, 1-1j, 1+3j, 1+3j)), kbd=True),
    Pair(WINDOWS[3], MASK + '1 1 1 1 11010 0 1010 100 0 1100 1011 100 111000 11010 1100 0 1010 0 11010 111011',
         short_regions((4+3j, 3+4j, 3+2j, 5+3j, None, 4+3j, 2+3j, 1+3j)) + ((992, 1024, 3-5j),),
         reverse=True, previous=True),
    Pair(WINDOWS[4], '1 1 1 0 1 1011 1010 0 100 111010 1100',
         ((0, 8, 2-1j), (8, 16, 1j), (16, 20, 5-2j)), reverse=True, kbd=True),
    # The selected high band receives MDST energy from unselected bin 7.
    Pair(WINDOWS[5], '0 01 0 1 1 1 100 111000', ((8, 12, 1+5j),), previous=True),
)


def transition(kbd):
    if kbd:
        # The short edge of an MDST prototype retains alpha=4. Recover
        # the underlying Kaiser samples at every eighth point of the
        # 1024-point cumulative window, including its final endpoint.
        cumulative = [0.] + [x*x for x in slope(N, True)] + [1.]
        sums = list(accumulate(cumulative[i+1] - cumulative[i] for i in range(0, N+1, 8)))
        edge = [math.sqrt(x / sums[-1]) for x in sums[:-1]]
    else:
        edge = slope(128, False)
    return [0.] * 448 + edge + [1.] * 448


@lru_cache(None)
def projection(shape, rising, falling, previous, parity):
    """Seven MDCT-to-MDST inner products, ISO/IEC 23003-3 §7.7.2.3.1.

    Antisymmetrizing the cosine/sine product cancels the sum frequency.
    Project a source one block earlier for the overlapping window. The
    kernels for eight short transforms use the same prototype as long.
    """
    left = transition(rising) if shape in ('stop', 'stop-start') else slope(N, rising)
    right = transition(falling) if shape in ('start', 'stop-start') else slope(N, falling)
    window = left + right[::-1]
    weights = [a*b for a, b in zip(left, reversed(left))] if previous else [a*a for a in window]
    # Any interior bin of each parity gives the same seven products.
    k = 8.5 + parity
    taps = []
    for d in range(-3, 4):
        total = 0.
        for t, weight in enumerate(weights):
            phase = math.pi * (t + .5 + N/2) / N
            a = (k+d) * (phase + math.pi * previous)
            b = k * phase
            total += weight * (math.cos(a)*math.sin(b) - math.sin(a)*math.cos(b))
        taps.append(round(total / N, 6))
    return taps


def mdst(pair, mix, prior, rising):
    shape = pair.source[2]
    length = 128 if shape == 'short' else N
    out = [0.] * N
    for start in range(0, N, length):
        now = mix[start:start+length]
        sources = [now, prior] if prior else [now]
        for index, src in enumerate(sources):
            # Reflect across -1/2 and length-1/2 within this transform.
            padded = src[:3][::-1] + src + src[-3:][::-1]
            for parity in (0, 1):
                taps = projection(shape, rising, pair.kbd, bool(index), parity)
                for k in range(parity, length, 2):
                    out[start+k] += sum(a*b for a, b in zip(taps, padded[k:k+7]))
        rising, prior = pair.kbd, now
    return out


def reconstructed(pairs):
    """Reconstruct each L/R spectrum with the direct per-bin stereo matrix."""
    blocks = []
    for pair in pairs:
        _, _, shape, terms = pair.source
        left, right = map(spectrum, terms)
        if pair.tns == 'before':
            for channel in (left, right):
                predict(channel, range(12), 3, (2,))
        sign = -1 if pair.reverse else 1
        imag = [0.] * N
        if any(q.imag for _, _, q in pair.regions):
            mix = [(a + sign*b)/2 for a, b in zip(left, right)]
            for lo, hi, _ in pair.regions:
                mix[lo:hi] = left[lo:hi]
            prior = []
            if pair.previous:
                a, b = blocks[-1][2]
                size = 128 if shape == 'short' else N
                prior = [(x + sign*y)/2 for x, y in zip(a[-size:], b[-size:])]
            imag = mdst(pair, mix, prior, blocks[-1][1] if blocks else pair.kbd)
        for lo, hi, q in pair.regions:
            for k in range(lo, hi):
                a, b = left[k], right[k]
                left[k] = (1 - q.real/10)*a - q.imag/10*imag[k] + b
                right[k] = sign*((1 + q.real/10)*a + q.imag/10*imag[k] - b)
        if pair.tns == 'after':
            for channel in (left, right):
                predict(channel, range(12), 3, (2,))
        blocks.append((shape, pair.kbd, (left, right)))
    return blocks


def reference(pairs):
    return synthesize(reconstructed(pairs))

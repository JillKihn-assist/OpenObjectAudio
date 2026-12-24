# SPDX-License-Identifier: Apache-2.0
"""Integer MPEG-H frequency-domain prediction (FDP) and direct synthesis of authored spectra.

The predictor follows the integer description shared by the Fraunhofer
(mpeghdec 4448b69, fdp.cpp) and Ittiam (libmpegh f7ff0ac, fd_chn_fdp_decode)
decoders. It is written from that description, independently of the OOA
bit reader. Only the two Q15 tap tables come from the local ROM file.
"""
from dataclasses import dataclass, field
import math
import re

from .mpegh_fd import N
from .mpegh_windows import synthesize

LINES = 132          # Prediction bandwidth of a 48 kHz, 1,024-line transform.
BAND_20 = 132        # Start of scale-factor band 20 (end of band 19).
BAND_21 = 144        # Start of band 21. max_sfb=21 codes 144 lines.
LIMIT = 31775
TNS_START = 4       # Start of scale-factor band 1.


def taps(rom):
    """Read the 129-entry s1/s2 tables of the pinned libmpegh ROM file."""
    with open(rom, encoding='utf-8') as source:
        text = source.read()

    def table(name):
        body = text.split(name + '[129]', 1)[1].split('=', 1)[1].split(';', 1)[0]
        values = [int(v) for v in re.findall(r'-?\d+', re.sub(r'/\*.*?\*/', '', body, flags=re.S))]
        assert len(values) == 129, name
        return values

    return table('ia_core_coder_fdp_s1'), table('ia_core_coder_fdp_s2')


def reflection(code):
    """Reflection coefficient of a 4-bit TNS code at 4-bit resolution."""
    q = code - 16 if code >= 8 else code
    return math.sin(math.pi * q / (16 + (1 if q < 0 else -1)))


def spacing(index):
    """Harmonic spacing in 1/256 lines for an 8-bit fdp_spacing_index."""
    value = 894 // 3 - index
    return (894 * 512 + value) // (2 * value)


def x_int(q, scale):
    # round(64 q^(4/3)) and round(2^((j+1)/4)), j = scale - 121. The
    # product is the dequantized line in units of 2^-9.
    power = round(64 * min(abs(q), 181) ** (4 / 3))
    j = scale - 121
    gain = 0 if j < 0 else 65536 if j > 62 else round(2 ** ((j + 1) / 4))
    value = (512 + power * gain) >> 10
    return -value if q < 0 else value


@dataclass
class History:
    previous: list = field(default_factory=lambda: [0] * LINES)
    earlier: list = field(default_factory=lambda: [0] * LINES)


def predict(history, top, index, s1, s2):
    """Sum the lines covered by each harmonic of a long transform."""
    estimate = [0] * LINES
    if top <= LINES or index is None:
        return estimate
    step = spacing(index)
    # A line i is centred at i + 1/2. For a harmonic h = centre / 256,
    # the open 1.5-bin neighbourhood is h - 2 < i < h + 1. The minimum
    # spacing is three bins, so these intervals are disjoint.
    for centre in range(step, (LINES + 1) * 256, step):
        whole, fraction = divmod(centre - 128, 256)
        phase = min(fraction, 256 - fraction)
        a = s1[phase] if whole % 2 else -s1[phase]
        start = centre // 256 - 1
        stop = (centre + 255) // 256 + 1
        for i in range(start, min(stop, LINES)):
            total = a * history.previous[i] + s2[phase] * history.earlier[i]
            assert abs(total) < 2 ** 31
            value = (abs(total) + 16384) >> 15
            estimate[i] = -value if total < 0 else value
    return estimate


def advance(history, lines, top, estimate):
    """Update the integer history. Lines above the update range restart at zero."""
    end = min(top, LINES)
    following = History()
    for i in range(end):
        q, scale = lines.get(i, (0, 0))
        following.earlier[i] = history.previous[i]
        following.previous[i] = max(-LIMIT, min(LIMIT, x_int(q, scale) + estimate[i]))
    return following


@dataclass(frozen=True)
class Channel:
    terms: tuple            # (line, q, scale); a short line includes 128 * window.
    top: int = BAND_21      # End of max_sfb in lines (long) or 0 for no bands.
    fdp: int = None         # fdp_spacing_index, or None when absent.


def uniform(scale, top, fdp, body):
    """A channel whose lines share one scale factor, written as 'line:q ...'."""
    terms = tuple((int(k), int(q), scale) for k, q in (term.split(':') for term in body.split()))
    return Channel(terms, top, fdp)


@dataclass(frozen=True)
class Frame:
    channels: tuple
    independent: bool = False
    shape: str = 'long'     # long, start, short, stop, stop-start
    stereo: tuple = ()      # () for L/R, ('ms',) or ('real', alpha, sign).
    tns: tuple = (None, None)  # Signed 4-bit code of one first-order filter per channel.


class Decoder:
    """Reference reconstruction of a sequence of FDP-coded signals.

    Two signals form a channel pair. Any other count is a set of separate
    single-channel elements, such as a mono bed followed by object signals.
    """

    def __init__(self, s1, s2, signals=2):
        self.s1, self.s2, self.signals = s1, s2, signals
        self.reset()

    def reset(self):
        self.history = [History() for _ in range(self.signals)]

    def spectra(self, frame):
        result, estimates = [], []
        for ch, channel in enumerate(frame.channels):
            bins = [0.] * N
            lines = {}
            for index, q, scale in channel.terms:
                bins[index] += math.copysign(abs(q) ** (4 / 3), q) * 2 ** ((scale - 100) / 4)
                if frame.shape != 'short' and index < LINES:
                    lines[index] = (q, scale)
            prior = History() if frame.independent else self.history[ch]
            if frame.shape == 'short' or not channel.top:
                self.history[ch] = History()
                estimate = [0] * LINES
            else:
                index = None if frame.independent else channel.fdp
                estimate = predict(prior, channel.top, index, self.s1, self.s2)
                self.history[ch] = advance(prior, lines, channel.top, estimate)
            for i, value in enumerate(estimate):
                bins[i] += 512 * value
            code = frame.tns[ch] if ch < len(frame.tns) else None
            if code is not None:
                # One all-pole stage from band 1 (line 4) to max_sfb, after FDP.
                r, state = reflection(code), 0.
                for i in range(TNS_START, channel.top):
                    bins[i] -= r * state
                    state = bins[i]
            result.append(bins)
            estimates.append(estimate)
        if len(result) != 2:
            return tuple(result), estimates
        left, right = result
        if frame.stereo and frame.stereo[0] == 'ms':
            left, right = [m + s for m, s in zip(left, right)], [m - s for m, s in zip(left, right)]
        elif frame.stereo:
            _, alpha, sign = frame.stereo
            mix = [(a, b - alpha * a) for a, b in zip(left, right)]
            left, right = [a + s for a, s in mix], [sign * (a - s) for a, s in mix]
        return (left, right), estimates


def reference(frames, s1, s2, decoder=None):
    decoder = decoder or Decoder(s1, s2, len(frames[0].channels))
    blocks = [(frame.shape, False, decoder.spectra(frame)[0]) for frame in frames]
    return synthesize(blocks)

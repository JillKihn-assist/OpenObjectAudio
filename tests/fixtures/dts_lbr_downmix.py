# SPDX-License-Identifier: Apache-2.0
"""Self-authored DTS Express embedded stereo pairs (TS 102 114 §9.6.6)."""
from .dts_lbr_residual import chunk, le


def _layers(signs, selectors, *, embedded=False):
    # Two one-bit subbands, neutral LPC and constant gain. A copied quarter
    # consumes no time samples, but each band keeps its coding-method bit.
    data = b''
    for first in range(0, len(signs), 2):
        count = min(2, len(signs) - first)
        auxiliary = embedded and first == 0
        # Give the mix its own prediction and flat gain. The original
        # signals have an independent predictor and a rising envelope.
        bits = le(0xc0, 8) + (le(7 if auxiliary else 9, 4) + le(8, 4) * 15) * (2 * count)
        for start in (0, 4):
            if count == 2:
                bits += '0' * 8
            for ch in range(first, first + count):
                bits += '0' + ''.join(signs[ch][i] for i in range(start, start + 4) if not selectors[ch][i])
        curve = '0011111010' + '0' + '1110101000100' + '0' + '0110010' + '0001' * 5
        envelope = '0001' * 8 if auxiliary else curve
        data += chunk(64 + first // 2, bits + envelope * (2 * count))
    return data


def stereo_pairs(groups, flags, wrap, lfe):
    """Three AUs with ECS, and the same full-band channels coded directly."""
    full = (groups & 1) + (groups & 2) + ((groups & 4) >> 1)
    bass = lfe if groups & 8 else b''
    # Each channel has a distinct 32-sample sign pattern for each quarter.
    signs = [[le(8 * ch + i + 1, 32) for i in range(8)] for ch in range(full + 2)]
    local = [(0,) * 8] * (full + 2)
    compressed = direct = b''
    for frame in range(3):
        select = [[(frame + ch + i) % 3 for i in range(8)] for ch in range(full)]
        codes = ''.join(('0', '10', '11')[s] for row in select for s in row)
        ecs = chunk(11, le(0, 7) + le(2, 7) + codes)
        expanded = [[signs[s - 1 if s else ch][i] for i, s in enumerate(row)]
                    for ch, row in enumerate(select, 2)]
        compressed += wrap(ecs + bass + _layers(signs, local[:2] + select, embedded=True),
                           groups=groups, flags=flags | 0x20)
        direct += wrap(bass + _layers(expanded, local[2:]), groups=groups, flags=flags)
    return compressed, direct

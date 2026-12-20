# SPDX-License-Identifier: Apache-2.0
"""Original SIMPLE/ASF 5.0 and 5.1 signals and A-JOC dry plus wet matrix words."""
from ac4_ajoc_cli import frame, updates
from ac4_mp4 import bits


def broadband(left, right, lfe_scale=None):
    # Part 1 Tables 25, 39–42, B.4. One 51-band book 1 section through
    # bin 1279. A +1 in the second line of three quads, equal gains.
    def track(quads, scale):
        symbols = [(1, 1)] * 320
        for i in quads:
            symbols[i] = (0b01110, 5)
        return [(1, 4), (31, 5), (19, 5)] + symbols + [(scale, 8), (1, 1), (1, 1), (0, 1)]

    info = [(1, 1), (51, 6)]
    quiet = [(0, 4), (0, 5), (100, 8), (0, 1)]
    quiet_info = [(1, 1), (1, 6)]
    # SIMPLE, optional LFE bin 0, config 0, L/R and Ls/Rs, then mono C.
    header = [(0, 3)]
    if lfe_scale is not None:
        header += [(1, 3), (1, 4), (0, 5), (0b01111, 5), (lfe_scale, 8), (0, 1)]
    return (header + [(0, 4)] + info * 2 + track((0, 96, 300), left) + track((8, 100, 315), right)
            + [(0, 1)] + quiet_info * 2 + quiet * 2 + [(0, 1)] + quiet_info + quiet)


def matrix(seq):
    # Part 2 §6.2.5, Annex A. Three enabled decorrelators. Fade all
    # targets up for 64 slots, then down over the last AU and its trim.
    header = [(3, 3), (7, 3)]
    if seq == 4:
        return header + [(0, 3), (1, 2), (0, 5), (35, 6), (1, 1)]
    if seq % 2:
        return header + [(7, 3), (0, 2), (1, 1)]
    header += [(7, 3), (1, 2), (0, 5), (63 if seq == 0 else 0, 6)]
    header += [(0b11011, 5), (0b10000, 5), (0b110, 3)]  # sparse, coarse, 3 bands
    header += [(0b11100, 5)]                           # dense, fine, 1 band
    header += [(0b11111, 5), (0, 5), (0b100, 3)]       # wet only, coarse, 1 band
    # Row 0. L=30 throughout. W0 indices 13,12,8 via modulo-21
    # frequency deltas 20,17. W1=8 throughout.
    words = [(1, 1), (15, 4), (0, 2), (0x34, 6), (4, 3), (0x38, 6), (7, 3), (0, 2)]
    # Row 1. R=40, W0=17, W2=25. All other indices at zero gain.
    words += [(0, 1), (0x450, 11), (0, 3), (0x12, 5), (0, 1), (0x44, 7)]
    # Row 2. W0=14, no direct signal.
    return header + words + [(0xd4, 8)]


def wet_program(lfe=False):
    packets = []
    for seq, (left, right) in enumerate(((116, 104), (84, 112), (84, 80), (112, 104), (100, 116))):
        independent = seq % 2 == 0
        scale = (120, 104, 100, 116, 96)[seq] if lfe else None
        audio = bits(broadband(left, right, scale) + matrix(seq) + [(0, 2)]
                     + updates(3, independent, seq * 33, lfe))
        packets.append(frame(4 if lfe else 3, seq, objects=3, independent=independent, audio=audio))
    return packets

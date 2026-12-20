# SPDX-License-Identifier: Apache-2.0
"""Stereo FD with per-channel windows, TNS and arithmetic histories."""
from .mpegh_fd import align, bits
from .mpegh_tns import predict
from .mpegh_windows import SIDE, UNITS, spectrum, synthesize


def shared(i):
    code, (left, right, end), _, _ = UNITS[i]
    return bytes.fromhex(code), (left, right, end, left - 1)


def lane(i, ch, ics='', offset=0, field=''):
    # Insert TNS or a reset after the last scale factor, using the bit
    # offset in the original channel payload. ICS follows the gain.
    code, offsets, _, _ = UNITS[i]
    raw = bits(bytes.fromhex(code))[offsets[ch]:offsets[ch + 1]]
    if field:
        raw = raw[:offset] + field.replace(' ', '') + raw[offset:]
    return raw[:8] + ics.replace(' ', '') + raw[8:]


def pair(header, left, right):
    prefix = header.replace(' ', '')
    length = len(prefix)
    end = length + len(left) + len(right)
    common_ltpf = 5 if prefix[4] == '0' else length - 1
    return align(prefix + left + right), (length, length + len(left), end, common_ltpf)


# Each header starts with independence, core modes, TNS and common_window.
# Separate channels then carry common_ltpf and, for TNS, on_lr/both[/right].
# Each ICS gives sequence, KBD, band count and any short-window grouping.
FRAMES, BOUNDARIES = zip(*(
    shared(0),
    pair('0 00 1 0 0 100',
         lane(1, 0, '01 0 000101', 15, '01 1 110001 0010 00 0010 1111'),
         lane(1, 1, '01 1 000101')),
    # One group on the left, 2+1+3+2 on the right. AU 1 left carries
    # the same quantized pairs as UNITS[6], which precedes UNITS[7].
    pair('0 00 0 0 0', lane(7, 0, '10 1 1110 1111111'), lane(2, 1, '10 0 0010 1001101')),
    pair('0 00 1 0 0 11',
         lane(8, 0, '11 0 000101', 15, '01 0 110001 0001 10 010'),
         lane(3, 1, '10 1 1110 0000000', 142, '0000000 1 0 1110 001 10 001')),
    # Common sequence 1 with full M/S. Only the right lane expands its
    # arithmetic history from 64 to 512 pairs.
    pair('0 00 0 1 01 1 000101 1 10 0', lane(9, 0), lane(4, 1)),
    shared(10),
    shared(11),
    # Stagger the starts. The right channel uses the coded mid of
    # UNITS[10] and its dependent successor in UNITS[11].
    pair('1 00 0 0 0', lane(0, 0, '00 1 000011'), lane(6, 1, '01 0 000101')),
    pair('1 00 1 0 0 101',
         lane(6, 0, '01 0 000101'),
         lane(10, 0, '10 1 0001 1101111', 15, '1 0 1110 001 00 001 0000000')),
    pair('0 00 1 0 0 11',
         lane(7, 0, '10 1 1110 1111111', 23, '1 0 1110 001 10 001 0000000'),
         lane(11, 0, '11 0 000101', 15, '01 0 110001 0001 00 111')),
    # Rejoin in the opposite direction with unequal band counts.
    pair('0 00 0 1 01 0 000101 0 000011 00 0', lane(8, 0), lane(12, 0)),
    shared(10),
    # Reset only the right lane. The three zero flags following the
    # gain now signal disabled LTPF, FDP and current alias symmetry.
    pair('0 00 0 0 0', lane(11, 0, '11 0 000101'), lane(0, 1, '11 1 000011', 13, '1')),
))


# Explicit per-lane synthesis shapes. After each mixed pair, the two
# transitions are different even though the sequence bitfield is shared.
def reference(indices=range(len(FRAMES))):
    src = [unit[3] for unit in UNITS]
    m, s = src[9][0], src[4][1]
    # Before the selective M/S operation in UNITS[2].
    side = [(5, -2, 148), (134, 3, 148), (256, 1, 149), (386, -1, 151),
            (516, -4, 153), (641, -2, 151), (773, 2, 152), (896, 3, 154)]
    blocks = [
        (('long', False, src[0][0]), ('long', False, src[0][1])),
        (('start', False, src[1][0]), ('start', True, src[1][1])),
        (('short', True, src[7][0]), ('short', False, side)),
        (('stop', False, src[8][0]), ('short', True, SIDE)),
        (('start', True, m + s), ('stop-start', True, m + [(k, -q, gain) for k, q, gain in s])),
        (('short', False, src[10][0]), ('short', False, src[10][1])),
        (('stop', False, src[11][0]), ('stop', False, src[11][1])),
        (('long', True, src[0][0]), ('start', False, src[6][1])),
        (('start', False, src[6][0]), ('short', True, src[10][0])),
        (('short', True, src[7][0]), ('stop', False, src[11][0])),
        (('stop-start', False, src[8][0]), ('start', False, src[12][0])),
        (('short', False, src[10][0]), ('short', False, src[10][1])),
        (('stop', False, src[11][0]), ('stop', True, src[0][1])),
    ]
    filters = {
        (1, 0): (range(20), 4, (2, -1)),
        (3, 0): (range(19, -1, -1), 3, (2,)),
        (3, 1): (range(1023, 895, -1), 3, (1,)),
        (8, 1): (range(4), 3, (1,)),
        (9, 0): (range(127, -1, -1), 3, (1,)),
        (9, 1): (range(20), 3, (-1,)),
    }
    lanes = [[], []]
    for i in indices:
        for ch, (shape, kbd, terms) in enumerate(blocks[i]):
            bins = spectrum(terms)
            if (i, ch) in filters:
                predict(bins, *filters[i, ch])
            lanes[ch].append((shape, kbd, (bins,)))
    return [(left[0], right[0]) for left, right in zip(*map(synthesize, lanes))]

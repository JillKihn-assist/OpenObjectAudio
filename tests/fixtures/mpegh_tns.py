# SPDX-License-Identifier: Apache-2.0
"""Mixed MPEG-H KBD/sine frames with authored TNS bits and direct LPC synthesis."""
import math

from .mpegh_fd import VARIABLE, align, bits
from .mpegh_windows import MID, SIDE, UNITS, spectrum, synthesize


# Keep the original arithmetic payloads. The final independent pair has
# 49/2 bands and a nonzero bin at 801, above the long TNS limit (bin 672).
BASE = (*UNITS, (VARIABLE[1][0], (24, 289, 323), 'long', VARIABLE[1][1]))
KBD = {1, 3, 4, 6, 8, 10, 11, 13}

# Insert the CPE TNS header after common_ltpf, and any individual data
# immediately after that channel's last scale delta (original bit offsets).
# The expected bin ranges and signed coefficients are specified separately.
TNS = {
    # Common, three long filters. The middle filter skips one band.
    0: ('11' '11 1 101111 0010 00 0001 1110 000001 0000 000001 0001 11 101', ()),
    # Separate left and right. Order 15, then compressed 3-bit resolution.
    1: ('011', ((33, '01 1 110000 1111 10 0001 0000 0000 0000 1111 0000 0000 0001'
                     ' 0000 0000 1111 0000 0000 0000 1111'),
                (94, '01 0 110000 0010 01 10 01'))),
    # Common, after selective M/S. The first two short windows are in
    # one scale group but have distinct filters.
    2: ('11' '1 0 1110 011 00 001 110 111' '1 1 1110 001 10 0011'
        '0 0 0 0 0' '1 0 1110 010 01 01 11', ()),
    # Side only, before selective M/S, last window, order 7.
    3: ('0001', ((633, '0000000 1 1 1101 111 11 001 111 010 000 000 001 111'),)),
    # Left only, after stereo processing.
    4: ('0100', ((33, '01 1 110000 0010 10 1110 0011'),)),
    # Common, 14/2 bands. Filter all eight windows in one group.
    7: ('11' + '1 0 1101 001 00 001' * 8, ()),
    13: ('11 01 0 110000 0001 10 010', ()),
}


def encode(i):
    source, (left, right, end), _, _ = BASE[i]
    data = bits(bytes.fromhex(source))
    stereo, channels = TNS.get(i, ('', ()))
    stereo = stereo.replace(' ', '')
    payload = data[:3] + str(int(i in TNS)) + data[4:7] + str(int(i in KBD)) + data[8:left] + stereo
    r = right + len(stereo)
    start = left
    for pos, codes in channels:
        field = codes.replace(' ', '')
        payload += data[start:pos] + field
        start = pos
        if pos < right:
            r += len(field)
    payload += data[start:end]
    return align(payload), (left + len(stereo), r, len(payload), left - 1)


FRAMES, BOUNDARIES = zip(*(encode(i) for i in range(len(BASE))))


def predict(bins, indices, resolution, codes):
    """Expand reflection coefficients into a prediction polynomial."""
    lpc = [1.]
    for q in codes:
        reflection = math.sin(math.pi * q / (2**resolution + (1 if q < 0 else -1)))
        lpc = [a + reflection * b for a, b in zip(lpc + [0.], [0.] + lpc[::-1])]
    for j, k in enumerate(indices):
        bins[k] -= sum(a * bins[indices[j - delay]]
                       for delay, a in enumerate(lpc[1:j + 1], 1))


def filtered(i):
    left, right = map(spectrum, BASE[i][3])
    if i == 0:
        for channel in (left, right):
            predict(channel, range(8, 12), 4, (1, -2))
            predict(channel, range(3, -1, -1), 4, (-3,))
    elif i == 1:
        predict(left, range(19, 3, -1), 4, (1, 0, 0, 0, -1, 0, 0, 1, 0, 0, -1, 0, 0, 0, -1))
        predict(right, range(4, 20), 3, (-2, 1))
    elif i == 2:
        for channel in (left, right):
            predict(channel, range(8), 3, (1, -2, -1))
            predict(channel, range(135, 127, -1), 4, (3,))
            predict(channel, range(896, 904), 3, (1, -1))
    elif i == 3:
        mid, side = spectrum(MID), spectrum(SIDE)
        predict(side, range(1023, 899, -1), 4, (1, -1, 2, 0, 0, 1, -1))
        for k, (m, s) in enumerate(zip(mid, side)):
            # Only band 0 and the final short band's high bins use M/S.
            left[k], right[k] = (m + s, m - s) if k % 128 < 4 or k >= 1008 else (m, s)
    elif i == 4:
        predict(left, range(19, 3, -1), 4, (-2, 3))
    elif i == 7:
        for start in range(0, 1024, 128):
            predict(left, range(start + 4, start + 128), 3, (1,))
            predict(right, range(start + 4, start + 8), 3, (1,))
    elif i == 13:
        predict(left, range(671, 3, -1), 3, (2,))
        predict(right, range(7, 3, -1), 3, (2,))
    return left, right


def reference(indices=range(len(BASE))):
    return synthesize([(BASE[i][2], i in KBD, filtered(i)) for i in indices])

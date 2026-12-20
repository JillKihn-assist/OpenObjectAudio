# SPDX-License-Identifier: Apache-2.0
"""Self-authored long-window MPEG-H AUs and decoded L/R spectral terms."""

# Each term is (bin, signed quantized value, scale). Bins shared by the
# mid and side channels have two terms so their scales apply before mixing.
HISTORY = [
    # Independent seed. The next AU uses both histories without a reset.
    ('880e2800182d19512d2900b9351950',
     ([(0, 5, 160), (1, -2, 160), (6, 1, 160), (10, -4, 160)],
      [(1, -1, 164), (2, 3, 164), (5, -2, 164), (11, 1, 164)])),
    ('080e2900e790716e9e020abb3ff6249a',
     ([(0, -2, 164), (2, 1, 164), (8, 4, 164), (11, 2, 164)],
      [(0, 3, 158), (4, 6, 158), (7, -2, 158), (9, 1, 158)])),
    # Reset the left history only. 8/6 bands, M/S mask 10110100.
    ('08203368a1002cc70ad7ff41ae9a0a2a52803666cae6ca7ee0',
     ([(0, 2, 161), (3, -3, 161), (8, 3, 161), (14, -2, 161), (16, 4, 161),
       (20, -2, 161), (0, -1, 165), (2, 4, 165), (13, 2, 165), (21, -1, 165)],
      [(0, 2, 161), (3, -3, 161), (8, 3, 161), (14, -2, 161), (20, -2, 161),
       (0, 1, 165), (2, -4, 165), (6, 1, 165), (13, -2, 165), (21, 1, 165)])),
    # Reset the right history only. 5/7 bands, full M/S.
    ('08143ca0000ad2980d239d49d0042836b48ecebd2e63fc',
     ([(0, -7, 160), (8, 2, 160), (18, -4, 160), (1, 5, 157), (3, 5, 157),
       (8, 2, 157), (21, 4, 157), (25, 1, 157)],
      [(0, -7, 160), (8, 2, 160), (18, -4, 160), (1, -5, 157), (3, -5, 157),
       (8, -2, 157), (21, -4, 157), (25, -1, 157)])),
    # ARITH_STOP on the left. The zero-band right channel signals a reset.
    ('081000a6013071a25588', ([(1, 2, 166), (5, -1, 166)], [])),
    # Two 49-band windows touch the last pair. The first expands into
    # the stopped region, the second consumes history at the upper edge.
    ('08c4209400000000000001c1b441170bbfffffffffffffffffff91ba5380089f1d7c15d9d8',
     ([(0, 4, 148), (5, -18, 148), (1022, 2, 148), (1023, -3, 148)],
      [(0, 3, 167), (1, -1, 167), (11, 4, 167), (15, 2, 167)])),
    ('08c4309f0000000000000fdcfe670cfffffffffffffffffffdf77b5420065708d986755340',
     ([(2, 3, 159), (22, -2, 159), (1023, 6, 159)],
      [(1, 2, 161), (9, -6, 161), (14, 3, 161)])),
    # Zero-band mid without reset, then scale deltas -4, +1, 0, +2.
    ('08001c9f052007381b82c0',
     ([(0, -1, 164), (1, 2, 164), (7, 2, 164), (9, -6, 164)],
      [(0, 1, 164), (1, -2, 164), (7, -2, 164), (9, 6, 164)])),
    ('081418a31c53000a65d1fb6eca5019e9081ec0',
     ([(0, -4, 163), (4, 2, 159), (8, 1, 160), (17, -1, 162)],
      [(1, -2, 165), (7, 1, 165), (11, 4, 165)])),
]

# Both arithmetic resets set on a dependent AU. Repeat the second AU's
# spectrum with different arithmetic codes and a different overlap.
HISTORY.append(('080e29016a8c694f74f02cb739a729b3a0', HISTORY[1][1]))

# Bit offsets of the two global gains and the start of alignment. This
# allows exact repacking with an extension or as a shared USAC payload.
BOUNDARIES = [
    (18, 74, 117), (18, 64, 128), (32, 129, 197), (24, 92, 183), (24, 65, 78),
    (24, 225, 294), (24, 219, 291), (24, 37, 84), (24, 100, 147), (18, 69, 132),
]

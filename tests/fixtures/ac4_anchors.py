# SPDX-License-Identifier: Apache-2.0
"""Self-authored AC-4 object anchors. TS 103 190-2 §6.2.8.7 and Tables 105–108."""
import math

from ac4_divergence import point
from ac4_mp4 import bits
from ac4_objects_cli import frame
from fixtures.ac4_adaptive import timing
from fixtures.ac4_width import OTHER_ONLY, XYZ


def anchors(screen=None, distance=None, *, width=None, divergence=None):
    # A missing field differs from a transmitted code of zero.
    mask = sum(bit for bit, value in ((1, width), (2, screen), (4, distance), (8, divergence))
               if value is not None)
    fields = [(0, 1), (mask, 4)]
    if width is not None:
        fields += [(1, 1)] + [(v, 5) for v in width]
    if screen is not None:
        factor, depth = screen
        fields += [(factor, 3), (depth, 2)]
    if distance is not None:
        fields += [(1, 1)] if distance == math.inf else [(0, 1), (distance, 4)]
    if divergence is not None:
        fields += [(0, 2), (divergence, 2)]
    return fields + [(0, 1)]  # No additional object data.


def anchor_frame():
    """Two delayed objects for both the C host and Python renderer."""
    fields = [(1, 1), (1, 1), (0, 2)] + timing(0, (0, 0), (1, 0))
    data = anchors((4, 1), 10, width=XYZ, divergence=1)
    fields += point(data, x=19, y=12, z=7, mask=4, snap=True)
    fields += OTHER_ONLY + [(2, 2)]
    fields += point(anchors((3, 3), math.inf), x=0, y=31, z=5, mask=1, snap=True)
    return frame(2, 0, index=3, oamd=bits(fields + [(6, 4)]))

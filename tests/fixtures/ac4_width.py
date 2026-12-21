# SPDX-License-Identifier: Apache-2.0
"""Self-authored AC-4 width fields. TS 103 190-2 §6.2.8.7 and Tables 105–106."""
from ac4_direct_qmf import direct
from ac4_divergence import point
from fixtures.ac4_adaptive import timing


OTHER_ONLY = [(0b0101100, 7)]  # PART_REUSE, fresh group of other properties.


def width(code, divergence=None):
    # Mode 0 repeats one radial value along X, Y and Z. The three
    # values in mode 1 precede the optional table index for divergence.
    radial = isinstance(code, int)
    fields = [(0, 1), (1 if divergence is None else 9, 4), (int(not radial), 1)]
    fields += [(value, 5) for value in ((code,) if radial else code)]
    if divergence is not None:
        fields += [(0, 2), (divergence, 2)]
    return fields + [(0, 1)]  # No additional object data.


def width_frame():
    fields = timing(0, (0, 0), (1, 0)) + point(width((5, 17, 29)), x=19, y=12, z=7)
    return direct(1, 0, 13, properties=fields + OTHER_ONLY + [(2, 2)])


# Python EAR 5bb17b4, objectbased.allo_extent.get_gains on the non-LFE
# channels of 4+5+0 in bus order. Position (-12/31, 19/31, 7/15).
# Pass the three codes divided by 31 as size_x, size_y and size_z.
XYZ = (5, 17, 29)
EAR = {
    (31, 0, 0): (.471225197207, .453260168159, .344437989729, 0, .154698132349, .149558268872,
                 .437822374665, .423275675240, .137758280016, .133181245107),
    (0, 31, 0): (.311147484106, .000000303772, .445013094732, 0, .454634147337, .237325657652,
                 .428427397577, .223645351942, .404850512561, .211337873996),
    (0, 0, 31): (.509137121466, .000000429428, .728246338346, 0, .247732169895, .129325152898,
                 .307618203130, .160587828261, .096796733437, .050531395890),
    XYZ: (.473844717304, .000000223078, .647175491225, 0, .416141845949, .223975127009,
          .307285793812, .165386815498, .094506816198, .050865291168),
    (23, 23, 23): (.438567465881, .366784977885, .455658915433, 0, .404722592829, .358891468398,
                   .252769251334, .217095332274, .192813474770, .157159580213),
}

# Same position, L/R only.
STEREO = {XYZ: (.877776291644, .479070748248), (23, 23, 23): (.750199029184, .661212081416)}

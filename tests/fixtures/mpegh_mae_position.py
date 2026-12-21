# SPDX-License-Identifier: Apache-2.0
"""Authored MPEG-H position conditions, downmix alternatives and OAM ramps."""
from . import mpegh_mae as mae, mpegh_oam as oam
from .mpegh_fd import align


def position_preset(identifier, codes, *, locked=False):
    # One condition on object group 77. Leave gain adjustable.
    az, el, distance = codes
    condition = f'1001101' '1' '00' f'{locked:01b}1{az:08b}{el:06b}{distance:04b}'
    return f'{identifier:05b}00000' '0000' + condition


OBJECTS = mae.group(77, (2, 3), position=True)
PRESET = position_preset(4, (138, 30, 13))  # +15°, −6°, ×2
SCENE = mae.scene([mae.BED, OBJECTS], [PRESET], maximum=3)


def alternatives(objects):
    # Base: bed +6 dB. Each downmix has one group condition. ID 0
    # sets −3 dB, ID 2 mutes. With objects, both target a different
    # group from the base, so merging would leave the bed at +6 dB.
    target = '1001101' if objects else '0110000'
    extension = ('01' '00010'
                 '0000000' '0000' '0' + target + '1' '01' '10111001' '10' +
                 '0000010' '0000' '0' + target + '0')
    groups = [mae.BED, mae.OBJECTS] if objects else [mae.BED]
    return mae.scene(groups, [mae.preset(7, 48, gain=203)], maximum=3 if objects else 1, extension=extension)


def motion(height):
    """Two ramps per AU. The preset and subsequent user offset differ."""
    def pair(a, b):
        return align('1' + oam.intra(a) + '1' + oam.intra(b))

    # The authored preset maps A to L/R and B to R/L or Tfr/Tfl.
    # Hidden AudioPreRoll ends at B's angles with both gains at unity.
    a = ((10, 2, 3, 32), (-30, 2, 0, 20))
    b = ((-30, height+2, 6, 8), (10, height+2, 3, 32))
    hidden = ((-30, height+2, 3, 32), (10, height+2, 3, 32))
    prior = oam.au(0, pair(a, hidden), True, roll='0')
    first = oam.au(0, pair(a, b), True, roll=oam.roll(prior))
    # −15°, +6°, ×0.5 maps the next targets to the same directions.
    c = ((30, -2, 3, 32), (-10, -2, 0, 20))
    d = ((-10, height-2, 6, 8), (30, height-2, 3, 32))
    second = oam.au(1, pair(c, d), True, roll='0')
    return oam.config(True, preroll=True), first, second

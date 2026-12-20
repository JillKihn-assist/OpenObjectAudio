# SPDX-License-Identifier: Apache-2.0
"""Self-authored ACE 5.1 full mixes with a signed stereo rendering exception."""
import dts_ace as ace


# Table 7-28 full-band rows C, L, R, Ls, Rs. The coded mono streams
# deliberately put the right channel first and the centre second.
FRONTS_SPLIT = ("lfe", "front_right", "centre", "front_left", "surround_left", "surround_right")
SURROUNDS_SPLIT = ("lfe", "surround_right", "centre", "surround_left", "front_left", "front_right")
FIRST = ((54, 54), (60, 0), (0, 60), (-54, 0), (0, 54))
SECOND = ((-54, 54), (0, -60), (60, 0), (0, 0), (-60, 0))


def sync(rows=FIRST, *, gain=None, smoothing=0, extend=False):
    # AP zero, no inline L&D, representation 0, preset 3, REM present.
    bits = "00000" + "0011" + "1" + ace.gain_bits(gain)
    # Table 7-36. Private, one signed matrix, 12-bit LR mask.
    bits += "0" + "00" + "1" + "0" + f"{2:012b}" + str(int(extend))
    for left, right in rows:
        bits += str(int(bool(right))) + str(int(bool(left)))
        for code in (left, right):
            if code:
                bits += f"{int(code < 0)}{abs(code):06b}"
    bits += "0" if smoothing is None else f"11{smoothing:05b}"
    return ace.split_pair(1, False, metadata=b"\x01" + ace.pack(bits))

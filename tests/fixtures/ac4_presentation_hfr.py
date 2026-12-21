# SPDX-License-Identifier: Apache-2.0
"""Two object programs sharing one 120000/1001 Hz transport. TS 103 190-2 §5.1.3."""
from ac4_hfr_ajoc import grouped
from ac4_mp4 import bits, dsi_v1
from ac4_objects_cli import frame
from fixtures.ac4_hfr import RATES, _source
from fixtures.ac4_presentations import multiplex


IDS = (33, 1)
INDEX = 11


def programs(fractions, *, group_offset=None):
    # Program 33 has two adaptive downmix objects, three reconstructed
    # points and an LFE. Its third group update targets the final sample.
    ajoc, direct = fractions
    upmix = grouped(RATES.get((INDEX, ajoc), INDEX), 400*ajoc if group_offset is None else group_offset)
    points = [frame(2, i, index=RATES.get((INDEX, direct), INDEX), independent=i == 0, dialnorm=100+i)
              for i in range(len(upmix)*ajoc//direct)]
    return upmix, points


def slices(units, fraction, bad_size=False):
    index = RATES.get((INDEX, fraction), INDEX)
    for n, unit in enumerate(units):
        sync, compat, pres, oamd, descriptor, audio, payloads = _source(unit, index)
        presentation, schedule, body = payloads
        if bad_size and not n:
            body = b'\xff\xfe' + body[2:]
        # The first slice carries all presentation bytes. Split audio_size
        # across slices and give the OAMD substream its own boundaries.
        for i in range(fraction):
            first = i == 0
            part = schedule[i*len(schedule)//fraction:(i+1)*len(schedule)//fraction]
            data = body[i:i+1] if i+1 < fraction else body[i:]
            yield (first*sync, compat, first*pres, first*oamd, descriptor, first*audio,
                   (presentation if first else b'', part, data))


def packets(units, fractions, *, reorder=True, bad_size=None):
    sources = [slices(u, f, bad_size == i) for i, (u, f) in enumerate(zip(units, fractions))]
    frames = []
    for seq, parts in enumerate(zip(*sources)):
        # Alternate the TOC inside a group, reversing its first and last
        # positions again every four transmissions. Physical slots stay fixed.
        order = (1, 0) if reorder and (seq + seq//4) % 2 == 0 else (0, 1)
        frames.append(multiplex(seq, INDEX, parts, ids=IDS, order=order, fractions=fractions,
                                physical=(5, 1, 3, 2, 4, 0)))
    return frames


def config(fractions):
    # Annex E.10–11. The two short IDs coincide. The extended ID distinguishes
    # A-JOC from direct objects, even when the DSI and TOC orders disagree.
    records = []
    for identifier, fraction in zip(IDS, fractions):
        fields = [(31, 5), (1, 3), (1, 1), (identifier & 31, 5), (0, 2), (fraction//2, 2), (0, 16)]
        if identifier == 33:
            core, group = [(2, 2)], [(2, 2), (1, 4), (2, 6)]
        else:
            core, group = [(0, 1)], [(0, 1)]
        body = bits(fields + core + [(0, 1), (4, 3), (1, 8), (0, 3)] + group + [(4, 4), (0, 5)])
        if identifier >= 32:
            body += bits([(0, 6), (1, 1), (identifier, 9)])
        records.append(bytes([1, len(body)]) + body)
    return dsi_v1(INDEX, presentations=records)

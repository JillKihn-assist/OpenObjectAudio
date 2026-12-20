# SPDX-License-Identifier: Apache-2.0
"""Self-authored adaptive A-JOC. TS 103 190-2 §§6.2.3.4, 6.2.5 and 6.2.8."""
from ac4_ajoc_cli import frame, transform_length
from ac4_mp4 import bits


def signals(m, lfe, seq, n, triple, silence, spx):
    # Part 1, book 1. Track 0 is LFE. Use seven bins at successively
    # lower scales to distinguish all sixteen full-band inputs.
    width = 3 if n <= 512 else 5

    def pulse(track):
        if silence == "all" or (silence and track == 1):
            return [(0, 4), (int(track != 0), width), (100, 8), (0, 1)]
        shift = (track-1)//7 if track else 0
        k = track - 7*shift
        scale = (120, 112, 108, 116, 104, 100, 92, 88)[k] - 4*(shift+seq)
        words = [(1, 1)] * (2 if track else 1)
        words[k//4] = ((15, 14, 10, 12, 8, 14, 10, 12)[k], 5)
        return [(1, 4), (len(words)-1, width)] + words + [(scale, 8), (0, 1)]

    transform = (1, 1) if n >= 1536 else (3 if n >= 768 else 2, 2)
    info = [transform, (2, 6)]
    active = 0 if silence == "all" else (1 << (m-1))-1
    fields = ([(1, 1), (active, m)] if silence else [(0, 1)]) + [(int(spx), 1)]
    if lfe:
        fields += [(1, 3 if n >= 1536 else 2)] + pulse(0)
    for i in range(1, m, 2):
        if i+2 == m:
            fields += [(int(triple), 1)]
            if triple:
                return fields + info + [(9, 4), (0, 4)] + pulse(i) + pulse(i+1) + pulse(i+2)
        # Pairs alternate separate and joint sf_info, with implicit ASF.
        fields += [(1, 1)] + info + [(0, 2)] if seq % 2 else [(0, 1)] + info*2
        fields += pulse(i) + pulse(i+1)
    if m % 2:
        fields += [(0, 1)] + info + pulse(m)
    return fields


def timing(offset, *points):
    fields = [(1, 1), (3, 2), (offset, 5), (len(points), 3)]
    for factor, ramp in points:
        fields += [(factor, 6), (ramp, 2)]
    return fields


def position(x, y=34):
    return [(1, 2), (x, 6), (y, 6), (19, 5), (3, 2), (0, 1)]


def metadata(count, lfe, seq, downmix):
    # Only AU 1 derives timing. Each side keeps its own position history.
    if downmix:
        fields = timing(7, (seq, 1))
    else:
        fields = [(1, 2)] if seq == 1 else timing(21, (seq+1, 2))
    if lfe:
        fields += [(2, 3)]
    if seq:
        return fields + [(6, 4)]*count
    for i in range(count):
        fields += position(i+2, 12) if downmix else position(62-i)
    return fields


def matrix(m, wet, *, hold=False, delta=False):
    # m diagonal rows at +1025/1024, then a difference or wet-only row.
    u = m + 1
    fields = ([(1, 3), (1, 1)] if wet else [(0, 3)]) + [((1 << u)-1, u)]
    if hold:
        return fields + [(0, 2), (1, 1)]
    fields += [(1, 2), (0, 11)]
    if delta:
        # Dense +0 DT words on every dry and wet column.
        return fields + [(30, 5)]*u + [(0, 1)] + [(2, 2)]*(u*(m+wet))
    words = [(1, 1)]
    positive, negative, decor = (15, 4), (0x159, 9), (0xd4, 8)
    for i in range(m):
        fields += [(31, 5), (1 << (m-i-1), m)]
        words += [positive]
        if wet:
            fields += [(int(i == 0), 1)]
            if i == 0:
                words += [decor]  # +820/1024
    if wet:
        return fields + [(31, 5), (0, m), (1, 1)] + words + [decor]
    fields += [(31, 5), ((1 << (m-1)) | 1, m)]
    return fields + words + ([positive] if m > 1 else []) + [negative]


def packet(m, lfe, seq, *, index=13, triple=False, wet=False, silence=False, spx=False,
           dmx=None, umx=None, control=None, extension=False, **options):
    u = m + 1
    options.setdefault('compat', 1 if m <= 6 else 2 if m <= 8 else 3 if m <= 10 else 7)
    fields = signals(m, lfe, seq, transform_length(index), triple, silence, spx)
    fields += dmx if dmx is not None else metadata(m, lfe, seq, True)
    fields += [(int(extension), 1)]
    fields += control if control is not None else matrix(m, wet, hold=seq != 0)
    # One main dialogue object, m variable-length coefficients then reuse.
    if seq == 0:
        fields += [(1, 1), (0, 1), (0, 2), (1 << (u-1), u)]
        fields += [((0, 1), (15, 4), (17, 5))[i % 3] for i in range(m)]
    else:
        fields += [(1, 2)]
    fields += umx if umx is not None else metadata(u, lfe, seq, False)
    return frame(3+lfe, seq, index=index, independent=seq == 0, objects=u, adaptive=True, dmx_count=m,
                 presentation=bits([(0, 1), (100, 7), (0, 1), (1, 5), (0, 4)]), audio=bits(fields), **options)


def program(m, lfe, **options):
    return [packet(m, lfe, seq, **options) for seq in range(3)]

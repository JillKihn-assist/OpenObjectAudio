# SPDX-License-Identifier: Apache-2.0
"""ETSI TS 102 114 Tables 7-2, 7-7 and E-2. ExSS assets and programme masks."""
from binascii import crc_hqx
from struct import pack


def bits(*fields):
    return ''.join(f'{value:0{width}b}' for width, value in fields)


def asset(core, *, kind=19, channels=2, rate=48000, extra=b'', static=True,
          delay=0, offset=0, sync=True, declared=None, stream_id=0, distance=1, speaker_mask=True):
    """Return one descriptor (without ID) and the matching payload."""
    body = b'' if kind in (5, 14, 17) else core
    if body and sync:
        body = bytes.fromhex('02b09261') + core[4:]
    descriptor = ''
    if static:
        code = {24000: 11, 32000: 2, 44100: 6, 48000: 12, 96000: 13, 192000: 14}[rate]
        groups = {1: 1, 2: 2, 4: 6, 5: 7, 6: 0xf, 8: 0x84b}[channels]
        descriptor += bits((3, 0), (5, 23), (4, code), (8, channels - 1), (1, 1))
        descriptor += '0' * ((channels > 2) + (channels > 6))
        descriptor += '1' + bits((2, 2), (12, groups)) if speaker_mask else '0'
        descriptor += '000'  # No speaker remapping.
    if kind in (5, 14):
        descriptor += bits((4, 0), (12, 0x041 if kind == 5 else 0x201))  # Core precedes ExSS.
    elif kind == 17:
        descriptor += bits((2, 0), (2, 1))  # XLL without a Core component.
    else:
        descriptor += bits((4, 0), (12, {19: 0x10, 20: 0x50, 21: 0x210}[kind]),
                           (14, (declared or len(core)) - 1), (1, sync))
        if sync:
            descriptor += bits((2, (1, 2, 4, 8).index(distance)))
    if kind in (5, 20):
        descriptor += bits((14, len(extra) - 1))
    elif kind in (14, 17, 21):
        descriptor += bits((16, len(extra) - 1), (1, offset is not None))
        if offset is not None:
            width = max(1, delay.bit_length())
            descriptor += bits((4, 4), (5, width - 1), (width, delay), (16, offset))
        descriptor += bits((3, stream_id))
    return descriptor, body + extra


def multiplex(assets, *, order, masks, links, clock=2, static=True, ticks=512):
    """Masks and compatibility links address IDs independently of storage order."""
    bodies = [assets[i][1] for i in order]
    text = bits((1, static))
    if static:
        text += bits((2, clock), (3, ticks // 512 - 1), (1, 0), (3, len(masks) - 1),
                     (3, len(assets) - 1)) + '1' * len(masks)
        text += ''.join(bits((8, mask)) for mask in masks) + '0'
    text += ''.join(bits((16, len(body) - 1)) for body in bodies)
    for i in order:
        descriptor = bits((9, 23), (3, i)) + assets[i][0]
        text += descriptor.ljust(24 * 8, '0')
    text += ''.join(str(int(link is not None)) for link in links)
    text += ''.join(bits((5, link)) for link in links if link is not None)
    # A short header has 67 bits before the static flag. Leave space for
    # CRC16 and keep the 24-byte directory budget for smaller fixtures.
    size = max(24 + 24 * len(assets), 4 * ((67 + len(text) + 16 + 31) // 32))
    text = bits((32, 0x64582025), (11, 0), (8, size - 1), (16, size + sum(map(len, bodies)) - 1)) + text
    header = int(text.ljust((size - 2) * 8, '0'), 2).to_bytes(size - 2, 'big')
    return header + pack('>H', crc_hqx(header[5:], 0xffff)) + b''.join(bodies)


def packet(cores, *, order=None, links=None, kind=19, channels=2, rate=48000,
           extra=b'', static=True, delay=0, offset=0, sync=True, declared=None):
    """Asset IDs stay fixed when the descriptor and data order change."""
    if order is None:
        order = tuple(range(len(cores)))
    if links is None:
        links = tuple(range(len(cores)))
    if not static and (len(cores) != 1 or len(links) != 1):
        raise ValueError('multi-asset fixture requires static fields')
    assets = [asset(core, kind=kind, channels=channels, rate=rate, extra=extra, static=static,
                    delay=delay, offset=offset, sync=sync, declared=declared) for core in cores]
    return multiplex(assets, order=order, masks=[1 << i for i in range(len(links))], links=links,
                     clock={32000: 0, 44100: 1}.get(rate, 2), static=static)


def core_parts(core, distance, *, cuts=None, inherit=False, channels=2, rate=48000, speaker_mask=True):
    """Construction 19 contributions. Cuts are cumulative byte offsets into the Core."""
    if cuts is None:
        cuts = tuple(len(core) * i // distance for i in range(1, distance))
    offsets = (0, *cuts, len(core))
    assert len(offsets) == distance + 1 and offsets[1] >= 4
    return tuple(asset(core[a:b], sync=not a, distance=distance, static=not inherit or not a,
                       channels=channels, rate=rate, speaker_mask=speaker_mask)
                 for a, b in zip(offsets, offsets[1:]))


def split_core(core, distance, *, cuts=None, inherit=False, channels=2, rate=48000, speaker_mask=True, ticks=512):
    """One physical ExSS 0 AU per fragment. Only the first carries the Core sync."""
    parts = core_parts(core, distance, cuts=cuts, inherit=inherit, channels=channels, rate=rate,
                       speaker_mask=speaker_mask)
    clock = {32000: 0, 44100: 1}.get(rate, 2)
    return tuple(multiplex([part], order=(0,), masks=(1,), links=(0,), clock=clock,
                           static=not inherit or not i, ticks=ticks) for i, part in enumerate(parts))


def split(au):
    """Separate a BE16 Core and the payload of a short ExSS 0 header."""
    size = 0 if au.startswith(bytes.fromhex('64582025')) else 1 + ((int.from_bytes(au[5:8], 'big') >> 4) & 0x3fff)
    start = (size + 3) & ~3
    header = 1 + ((int.from_bytes(au[start+5:start+7], 'big') >> 5) & 255)
    return au[:size], au[start+header:]


def layers(units, buffered=False):
    cores, extras = zip(*(split(au) for au in units))
    tail = b''
    for i, core in enumerate(cores):
        data = extras[i]
        offset = 0
        if buffered:
            # Each AU completes its own XLL using the previous prefix,
            # and begins the next XLL. AU 0 only primes the buffer.
            offset = None if i + 1 == len(cores) else len(tail)
            upcoming = extras[i + 1] if offset is not None else b''
            data, tail = tail + upcoming[:4], upcoming[4:]
        yield core, data, offset


def embedded(units, kind, channels, rate=48000, buffered=False):
    return tuple(packet([core], kind=kind, channels=channels, rate=rate, extra=data if kind != 19 else b'',
                        static=not i, offset=offset, delay=buffered)
                 for i, (core, data, offset) in enumerate(layers(units, buffered)))

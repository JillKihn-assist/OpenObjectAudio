# SPDX-License-Identifier: Apache-2.0
"""ETSI TS 102 114 Tables 7-2, 7-7 and E-2. Synchronized in-asset Core."""
from binascii import crc_hqx
from struct import pack


def bits(*fields):
    return ''.join(f'{value:0{width}b}' for width, value in fields)


def packet(cores, *, order=None, links=None, kind=19, channels=2, rate=48000,
           extra=b'', static=True, delay=0, offset=0, sync=True, declared=None):
    """Asset IDs stay fixed when the descriptor and data order change."""
    if order is None:
        order = tuple(range(len(cores)))
    if links is None:
        links = tuple(range(len(cores)))
    if not static and (len(cores) != 1 or len(links) != 1):
        raise ValueError('multi-asset fixture requires static fields')
    size = 24 + 24 * len(cores)
    bodies = [bytes.fromhex('02b09261') + cores[i][4:] + extra for i in order]
    text = bits((32, 0x64582025), (11, 0), (8, size - 1), (16, size + sum(map(len, bodies)) - 1), (1, static))
    if static:
        clock = {32000: 0, 44100: 1}.get(rate, 2)
        text += bits((2, clock), (3, 0), (1, 0), (3, len(links) - 1),
                     (3, len(cores) - 1)) + '1' * len(links)
        text += ''.join(bits((8, 1 << i)) for i in range(len(links))) + '0'
    text += ''.join(bits((16, len(body) - 1)) for body in bodies)
    for i in order:
        descriptor = bits((9, 23), (3, i))
        if static:
            code = {32000: 2, 44100: 6, 48000: 12, 96000: 13, 192000: 14}[rate]
            groups = {1: 1, 2: 2, 4: 6, 5: 7, 6: 0xf, 8: 0x84b}[channels]
            descriptor += bits((3, 0), (5, 23), (4, code), (8, channels - 1), (1, 1))
            descriptor += '0' * ((channels > 2) + (channels > 6))
            descriptor += bits((1, 1), (2, 2), (12, groups), (3, 0))
        descriptor += bits((4, 0), (12, {19: 0x10, 20: 0x50, 21: 0x210}[kind]),
                           (14, (declared or len(cores[i])) - 1), (1, sync))
        if sync:
            descriptor += '00'
        if kind == 20:
            descriptor += bits((14, len(extra) - 1))
        elif kind == 21:
            descriptor += bits((16, len(extra) - 1), (1, offset is not None))
            if offset is not None:
                descriptor += bits((4, 4), (5, 0), (1, delay), (16, offset))
            descriptor += '000'
        text += descriptor.ljust(24 * 8, '0')
    text += ''.join(str(int(link is not None)) for link in links)
    text += ''.join(bits((5, link)) for link in links if link is not None)
    header = int(text.ljust((size - 2) * 8, '0'), 2).to_bytes(size - 2, 'big')
    return header + pack('>H', crc_hqx(header[5:], 0xffff)) + b''.join(bodies)


def split(au):
    """Separate the existing BE16 fixtures using the two wire lengths."""
    size = 1 + ((int.from_bytes(au[5:8], 'big') >> 4) & 0x3fff)
    start = (size + 3) & ~3
    header = 1 + ((int.from_bytes(au[start+5:start+7], 'big') >> 5) & 255)
    return au[:size], au[start+header:]


def embedded(units, kind, channels, rate=48000, buffered=False):
    cores, extras = zip(*(split(au) for au in units))
    result = []
    tail = b''
    for i, core in enumerate(cores):
        data = extras[i] if kind != 19 else b''
        offset = 0
        if buffered:
            # Each AU completes its own XLL using the previous prefix,
            # and begins the next XLL. AU 0 only primes the buffer.
            offset = None if i + 1 == len(cores) else len(tail)
            upcoming = extras[i + 1] if offset is not None else b''
            data, tail = tail + upcoming[:4], upcoming[4:]
        result.append(packet([core], kind=kind, channels=channels, rate=rate, extra=data,
                             static=not i, offset=offset, delay=buffered))
    return tuple(result)

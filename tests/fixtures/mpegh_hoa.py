# SPDX-License-Identifier: Apache-2.0
"""Single-layer MPEG-H HOA with four fixed ambient transports."""
from math import cos, ldexp, pi, sin, sqrt

from .mpegh_bed import audio_bits, reference as transports
from .mpegh_fd import N, align, bits
from .mpegh_oam import ELEMENT, roll

# Each transport has its own absolute exponent, change and exception flag.
START = (0, 1, -1, 3)
FIRST = ((1, -1, 0, 2), (False, False, False, True))
SECOND = ((0, 1, -1, 1), (False, True, False, False))


def descriptor(*, order=1, minimum=1, maximum=4, length=0, phase=False,
               single=True, screen=False, nfc=False, pred=0, param=0):
    # HOADecoderConfig. No additional coders, no direction or vector data.
    head = f'{order:03b}{screen:01b}{nfc:01b}{minimum+1:03b}{single:01b}'
    spatial = '011' '0' '01' + f'{maximum:03b}{length:02b}' + '10' + str(int(phase))
    return align(head + spatial + '01' '0011' + f'{pred:02b}{param:02b}')


def config(*, hoa=None, sequence='PSS', preroll=False, default=0, level=12, reference=6,
           fragmented=False, last=False):
    if hoa is None:
        hoa = descriptor()
    count = len(sequence) + sequence.count('P')
    header = f'{level:08b}' '00011' '001' '00' '00' + f'{reference:06b}'
    group = '00000' '011' + f'{count-1:05b}'
    length = '1' + f'{default-1:08b}' if default else '0'
    ext = '11' '0111' + f'{len(hoa):04b}' + length + str(int(fragmented)) + bits(hoa)
    elements = '11' '0011' '0000' '00' if preroll else ''
    core = ''.join(ELEMENT[k] for k in sequence)
    elements += core + ext if last else ext + core
    # numElements - 1 includes the HOA extension and optional AudioPreRoll.
    extra = len(sequence) + preroll
    size = f'{extra:04b}' if extra < 15 else '1111' + f'{extra-15:08b}'
    return align(header + group + size + '0' + elements + '0')


def metadata(start, changes, exceptions, *, maximum=4):
    data = str(int(start is not None))
    width = (maximum + 3).bit_length()
    for ch, (delta, flag) in enumerate(zip(changes, exceptions)):
        if start is not None:
            data += f'{start[ch]+3:0{width}b}'
        zeros = {-1: 1, 0: 0}.get(delta, delta + 1)
        data += '0' * zeros + '1' + str(int(flag))
    return align(data)


def au(index, payload, *, sequence='PSS', prefix='', use_default=False, last=False):
    extension = '0'
    if payload is not None:
        extension = ('11' if use_default else '10' + f'{len(payload):08b}') + bits(payload)
    core = audio_bits(4, index, sequence=sequence)
    data = str(1 - index) + prefix + (core + extension if last else extension + core)
    return align(data)


def frames(*, sequence='PSS', preroll=False, use_default=False, last=False):
    first = metadata(START, *FIRST)
    second = metadata(None, *SECOND)
    prefix = ''
    if preroll:
        prior = metadata((0,) * 4, (0,) * 4, (False,) * 4)
        prefix = roll(au(0, prior, sequence=sequence, prefix='0', last=last))
    return (au(0, first, sequence=sequence, prefix=prefix, use_default=use_default, last=last),
            au(1, second, sequence=sequence, prefix='0' if preroll else '', last=last))


def reference(*, preroll=False):
    """Direct IMDCT, invert encoder attenuation, project each virtual direction."""
    axes = [(1., 0., sqrt(3.), 0.)]
    for azimuth in (0., 2*pi/3, -2*pi/3):
        h = sqrt(3.) * sqrt(1. - (1./3.)**2)
        axes.append((1., h*sin(azimuth), -sqrt(3.)/3., h*cos(azimuth)))
    pcm = []
    dry = transports(4, preroll=preroll)
    start = START
    for frame, (changes, exceptions) in enumerate((FIRST, SECOND)):
        for i in range(N):
            window = 1. - .5 * sin(pi * i / (2 * (N - 1)))**2
            encoder = (ldexp((.5 if flag else window) ** delta, exponent)
                       for exponent, delta, flag in zip(start, changes, exceptions))
            decoded = [x / gain for x, gain in zip(dry[frame*N + i], encoder)]
            pcm.append(tuple(sum(x * coefficient for x, coefficient in zip(decoded, basis))
                             for basis in zip(*axes)))
        start = tuple(exponent - delta for exponent, delta in zip(start, changes))
    return pcm

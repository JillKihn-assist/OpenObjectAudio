# SPDX-License-Identifier: Apache-2.0
"""Scalar-quantized MPEG-H HOA vectors with independently specified endpoints."""
from dataclasses import dataclass
from math import pi, sin

from .mpegh_fd import N, align
from .mpegh_hoa import config
from .mpegh_oam import roll
from .mpegh_hoa_dynamic import EMPTY, HOLD, RELEASE, VariableField, ambient


SCALAR = '01' '0101'  # ChannelType, NbitsQ
REUSE = '01' '00'
NEW = '01' '1' '0101'  # CodedVVecLength 1 also has NewChannelTypeOne.
CONTINUE = '01' '0' '0101'
TIMES = (0, 64, 128, 256, 384, 512, 768, 1024)


@dataclass(frozen=True)
class VectorField(VariableField):
    length: int = 0
    time: int = 3
    cosine: bool = False
    diff: int = 0

    def descriptor(self):
        head = f'{self.order:03b}00{self.minimum + 1:03b}1'
        spatial = f'{self.time:03b}{int(self.cosine)}{self.length:02b}10000'
        diff = f'{self.diff:0{(self.order - self.minimum).bit_length()}b}'
        vq = {1: '10', 2: '11', 3: '100'}[self.order]
        phase = '0' if self.minimum == 1 else ''
        return align(head + spatial + diff + vq + phase + '01' '0011' '0000')

    def config(self, preroll=False):
        return config(hoa=self.descriptor(), sequence=self.sequence, preroll=preroll,
                      level=13, reference=2)

    def column(self, words):
        start = (self.minimum + 1)**2 if self.length else 0
        return (0.,)*start + tuple((q - 128)*(self.order+1) / 128 for q in words)

    def weights(self):
        length = TIMES[self.time]
        for i in range(N):
            if i >= length:
                yield 1.
            elif self.cosine:
                yield sin(pi*i/(2*length))**2
            else:
                yield i/(length-1)

    def interpolated(self, targets):
        # Mix static endpoint fields separately, then interpolate in ACN space.
        left = self.expected([targets[0], *targets[:-1]])
        right = self.expected(targets)
        weights = list(self.weights())
        return [tuple((1-w)*u + w*v for u, v in zip(a, b))
                for w, a, b in zip(weights*len(targets), left, right)]


def moving(field, *, preroll=False):
    start = (field.minimum+1)**2 if field.length else 0
    count = (field.order+1)**2 - start
    slots = field.transports - (field.minimum+1)**2
    headers = [NEW if field.length == 1 else SCALAR, REUSE, SCALAR,
               CONTINUE if field.length == 1 else SCALAR]
    targets, frames = [], []
    for i, header in enumerate(headers):
        # Include both endpoints and the exact zero of the unsigned quantizer.
        values = (0, 255, 128, 1, 127, 129, 64, 192, 254, 160, 32, 96, 17, 228, 91, 85)
        vectors = [bytes(values[(k+3*ch+5*i) % len(values)] for k in range(count))
                   for ch in range(slots)]
        prefix = '0' if preroll else ''
        if preroll and i == 0:
            prior = [v[::-1] for v in vectors]
            targets.append(tuple(field.column(v) for v in prior))
            prefix = roll(field.frame(True, [header]*slots, prefix='0', vectors=b''.join(prior)))
        targets.append(tuple(field.column(v) for v in vectors))
        frames.append(field.frame(i == 0, [header]*slots, prefix=prefix, refresh=i == 3, vectors=b''.join(vectors)))
    return frames, field.interpolated(targets)[N if preroll else 0:]


def handoff():
    # A vector already active at the start of AU 1 continues to carry
    # ACN 3 for that AU. Only AU 2 omits that byte from the payload.
    field = VectorField(2, 0, 3, length=1, diff=1)
    full = bytes((255, 91, 0, 127, 128, 13, 246, 202))
    brief = full[:2] + full[3:]
    frames = [field.frame(True, (NEW, EMPTY), vectors=full),
              field.frame(False, (CONTINUE, ambient('10', 1)), refresh=True, vectors=full),
              field.frame(False, (REUSE, HOLD), vectors=brief),
              field.frame(False, (REUSE, RELEASE), vectors=full),
              field.frame(False, (REUSE, EMPTY), vectors=full)]
    column = field.column(full)
    muted = (*column[:3], 0., *column[4:])
    expected = field.expected([(column, None), (muted, 3), (muted, 3), (muted, 3), (column, None)])
    dry = field.dry(0, [(0, ())] * len(frames))
    for i, weight in enumerate(field.weights()):
        angle = pi*i/(2*N)
        for sample, scale in ((N+i, 1-sin(angle)**2), (3*N+i, weight*sin(angle)**2)):
            row = list(expected[sample])
            row[3] += column[3] * dry[sample] * scale
            expected[sample] = tuple(row)
    return field, frames, expected

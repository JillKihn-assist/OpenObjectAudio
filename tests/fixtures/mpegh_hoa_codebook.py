# SPDX-License-Identifier: Apache-2.0
"""Authored MPEG-H HOA VQ words and ACN endpoints from the local source ROM."""
from dataclasses import dataclass
from hashlib import sha256
import json
from math import cos, dist, radians, sin, tau
from pathlib import Path
import re

from .mpegh_directions import n3d
from .mpegh_fd import align, bits
from .mpegh_hoa_vectors import VectorField


@dataclass(frozen=True)
class VqField(VectorField):
    count_bits: int = 2

    def descriptor(self):
        descriptor = bits(super().descriptor())
        # The VQ count width follows DiffOrder, preceding the optional phase bit.
        start = 20 + (self.order-self.minimum).bit_length()
        width = 3 if self.order == 3 else 2
        return align(descriptor[:start] + f'{self.count_bits:0{width}b}' + descriptor[start+width:])

    def header(self, book, count=1, *, new=None):
        flag = '' if new is None else str(int(new))
        size = f'{count-1:0{self.count_bits}b}' if self.count_bits else ''
        return f'01{flag}0100{book:03b}{size}'

    def payload(self, book, entries, weight=0):
        # Signed one-based numbers keep the sign of dictionary entry zero.
        width = {0: 10, 7: (2, 4, 4)[self.order-1]}.get(book, 6)
        index = f'{weight:08b}' if len(entries) > 1 else ''
        return index + ''.join(f'{abs(e)-1:0{width}b}{int(e>0)}' for e in entries)


class Dictionaries:
    """Read raw coefficients directly and evaluate directional bases in Cartesian form."""
    def __init__(self, path, nodes):
        pin = Path(__file__).resolve().parents[2] / 'third_party/mpegh-hoa/codebook.json'
        data = Path(path).read_bytes()
        if sha256(data).hexdigest() != json.loads(pin.read_text('utf-8'))['source_sha256']:
            raise ValueError('expected the pinned MPEG-H HOA ROM')
        source = data.decode('utf-8')

        def values(name):
            body = source.split('ia_hoa_' + name + '[', 1)[1].split('{', 1)[1].split('}', 1)[0]
            return [float(x) for x in re.findall(r'-?\d+(?:\.\d+)?', body)]

        self.weights = values('weighting_cdbk_256x8')
        self.matrices = {order: values(f'coded_vec_q_mat_elems_{order}') for order in (1, 2, 3)}
        self.cicp = [n3d(s*cos(radians(a)), s*sin(radians(a)), c)
                     for a, s, c in zip(values('cicp_speakerd_azimuths'),
                                        values('sin_cicp_speaker_inclinations'),
                                        values('cos_cicp_speaker_inclinations'))]
        self.nodes = nodes

    def vector(self, field, book, entries, weight=0):
        size = (field.order+1)**2

        def atom(i):
            if book == 7:
                return self.matrices[field.order][size*i:size*(i+1)]
            if book == 3:
                angle = tau*(i+.745)/64
                return n3d(cos(angle), sin(angle), 0.)[:size]
            if book == 0:
                return n3d(*self.nodes[i])[:size]
            return self.cicp[i][:size]

        # Combine the full columns before dropping fixed ambient components.
        gains = self.weights[8*weight:8*weight+8] if len(entries) > 1 else [1.]
        gains += gains[6:8] * (len(entries)//2)
        result = [sum(v*g*(1 if e > 0 else -1) for v, g, e in zip(row, gains, entries))
                  for row in zip(*(atom(abs(e)-1) for e in entries))]
        if book != 2 and len(entries) > 1:
            scale = (field.order+1)/dist(result, [0.]*size)
            result = [x*scale for x in result]
        start = (field.minimum+1)**2 if field.length else 0
        return [0.]*start + result[start:]

# SPDX-License-Identifier: Apache-2.0
"""Exercise a C11 host against synthetic FBA, with an optional CLI comparison."""
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from truehd_fourth import THREE, evolution, fourth
from truehd_probe import MIXED
from truehd_matrix import rate_vector
from truehd_render import points, timeline
from truehd_render_clock import stream as clock_stream
from truehd_render_isf import oamd


def fixtures():
    # C, LFE, SR7300, two dynamic objects. All four substreams contribute.
    program = '0111' + '0001' + f'{6:010b}' + '010' + '00001'
    payload = oamd(program, [0] * 14, dynamic=2)
    yield 'mixed.oamd', payload
    yield 'mixed.thd', fourth(MIXED, 3, assignment=[*range(1, 14), 0], extra=evolution(payload))
    yield 'timeline.thd', timeline()
    yield 'high.thd', rate_vector(2, 160)[0]
    yield 'history.thd', clock_stream(8840)
    for name, aligned in [('untimed', None), ('aligned', True), ('unaligned', False)]:
        extra = evolution(points('L', snap=True), None, frame_aligned=aligned)
        yield f'{name}.thd', fourth(THREE, 0, values=(64, -96, 32), steps=(14,) * 3, extra=extra)


def check_speakers(raw):
    # First ramp at 55, interrupted at 87 after 32 of 65 steps.
    if len(raw) != 353 * 6 * 4:
        raise AssertionError(f'unexpected 5.1 byte count: {len(raw)}')
    for i, row in enumerate(struct.iter_unpack('=6f', raw)):
        incoming = min(1, max(0, i - 86) / 65)
        outgoing = min(32, max(0, i - 54)) / 65 * (1 - incoming)
        expected = (-96 / 512 * outgoing, (32 + i // 40) / 512 * incoming, 0, 64 / 512 * outgoing, 0, 0)
        if any(not math.isclose(x, y, abs_tol=4e-8) for x, y in zip(row, expected)):
            raise AssertionError(f'frame {i}: {row} != {expected}')


def run(host, renderer=None):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for name, data in fixtures():
            (root / name).write_bytes(data)
        subprocess.run([Path(host).resolve()], cwd=root, check=True)
        speakers = root / '5.1.pcm'
        if renderer or speakers.exists():
            check_speakers(speakers.read_bytes())
        if renderer:
            for target, stream, options in [('5.1', 'timeline', ()), ('7.1.4', 'mixed', ()),
                                             ('binaural', 'timeline', ('--filters', 'oar-direct'))]:
                pcm = root / f'{target}.pcm'
                if pcm.exists():
                    reference = root / f'{target}.f32le'
                    subprocess.run([renderer, '--target', target, *options, root / f'{stream}.thd', reference],
                                   check=True)
                    samples = struct.iter_unpack('=f', pcm.read_bytes())
                    if b''.join(struct.pack('<f', x) for x, in samples) != reference.read_bytes():
                        raise AssertionError(f'C host and CLI differ for {target}')


if __name__ == '__main__':
    run(*sys.argv[1:])

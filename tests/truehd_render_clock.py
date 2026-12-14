# SPDX-License-Identifier: Apache-2.0
"""Sparse OAMD over four 16-bit output-clock wraps in a 4.32 s FBA stream."""
import struct
import sys
import unittest

from truehd_fourth import THREE, evolution, fourth, plain_block
from truehd_probe import unit
from truehd_render import RenderCase, points


PERIOD = 1536
FRAMES = 135 * PERIOD
FIRST = 7 + 16 + 32  # Evolution offset, OAMD offset and one block factor.
WRAP = FIRST + 2 * PERIOD
ROW = struct.Struct('<6f')


def levels(au):
    # Different periods mark the LFE and both signed object columns.
    return 16 + au % 109, -32 - au % 83, 16 + au % 107


def stream(frames=FRAMES):
    events = {}
    for i, sample in enumerate(range(0, frames, PERIOD)):
        au, offset = divmod(sample, 40)
        # Swap L/R every 1536 frames. The 512-sample return reaches steady
        # state, while the 1536-sample outward ramp loses its last step.
        speakers, ramp = (('R', 'L'), '10') if i % 2 else (('L', 'R'), '01')
        timing = '0101' + '000' + '000001' + ramp + '1'
        payload = points(*speakers, lfe=True, snap=True, timing=timing)
        events[au] = evolution(payload, offset + 7)

    data = bytearray()
    lower = [plain_block([0] * n) for n in (2, 6, 8)]
    for au in range(frames // 40):
        time = (40 * au - WRAP) % 65536
        extra = events.get(au, b'')
        # Every column repeats 40 times per AU, so the restart XOR is zero.
        if au % 31 == 0:
            data += fourth(THREE, 0, time=time, values=levels(au), steps=(14, 14, 14), extra=extra)
        else:
            data += unit(b'', [*lower, plain_block(levels(au))], extra, input_timing=(time - 40) % 65536)
    return data


def reference(sample):
    if sample < FIRST:
        return (0,) * 6
    event, elapsed = divmod(sample - FIRST, PERIOD)
    if event % 2:
        swapped = (elapsed + 1) / 1537
        gain = 1
    else:
        phase = min(1, (elapsed + 1) / 513)
        swapped = (1536 / 1537) * (1 - phase) if event else 0
        gain = 1 if event else phase
    direct = gain - swapped
    lfe, a, b = levels(sample // 40)
    return ((a * direct + b * swapped) / 512, (b * direct + a * swapped) / 512,
            0, lfe * gain / 512, 0, 0)


class RenderClockTests(RenderCase):
    def test_sparse_updates_and_seek(self):
        data = stream()
        pcm = self.render(data)
        self.assertEqual(len(pcm), FRAMES * ROW.size)
        for i, actual in enumerate(ROW.iter_unpack(pcm)):
            expected = reference(i)
            if not all(abs(x - y) <= 1e-7 for x, y in zip(actual, expected)):
                self.fail(f'frame {i}: {actual} vs {expected}')

        # Wraps coincide with two interruptions, a steady hold and a ramp.
        # The event at 38455 was signalled before the restart at 38440.
        cuts = [(WRAP + i * 65536 - 11, 617) for i in range(4)]
        cuts += [(38440, 1541), (FRAMES - 123, 123)]
        for start, count in cuts:
            with self.subTest(start=start, frames=count):
                raw = self.render(data, '5.1', '--start-sample', str(start), '--frames', str(count))
                self.assertEqual(raw, pcm[start * ROW.size:(start + count) * ROW.size])


if __name__ == '__main__':
    RenderClockTests.exe = sys.argv.pop(1)
    unittest.main()

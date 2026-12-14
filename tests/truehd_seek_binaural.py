# SPDX-License-Identifier: Apache-2.0
"""Compare restored TrueHD headphone ranges with a continuous 7.1.4-to-ear render."""
import sys
import unittest

from truehd_fourth import THREE, evolution, fourth, minor
from truehd_render import points, timeline
from truehd_render_binaural import EARS, FILTERS, speaker_sweep
from truehd_render_clock import FRAMES, WRAP, stream
from truehd_seek import SeekCase


class BinauralSeekTests(SeekCase):
    def test_delayed_output_and_short_final_au(self):
        data = timeline()
        pcm = self.render(data, 'binaural', '--filters', 'oar-ambient')
        self.assertEqual(len(pcm), 353 * EARS.size)
        # The last AU has 33 frames. The delayed stream contributes frames
        # [0, 98), and drain supplies exactly the remaining 255.
        cuts = [(352, 1), (97, 2), (98, 255), (0, 353), (254, 3), (319, 34), (97, 2)]
        for limit in (1, 9):
            with self.subTest(limit=limit):
                stats = self.check_ranges(data, pcm, 2, cuts, '--target', 'binaural',
                                          '--interval', '40', '--max-checkpoints', str(limit))
                self.assertLessEqual(stats['checkpoints'], limit)
                self.assertEqual(stats['preroll_frames'], sum(s if limit == 1 else s % 40 for s, _ in cuts))
        self.invoke(data, '0 1\n352 2', '--target', 'binaural', reject=True)
        late = timeline(last_extra=evolution(points('L'), 33))
        self.invoke(late, '0 1', '--target', 'binaural', reject=True)

    def test_partial_first_block_and_offset_opt_in(self):
        values = (0, 96, 0)
        data = fourth(THREE, 0, values=values, steps=(14,) * 3,
                      extra=evolution(points('Ls', snap=True), None))
        data += minor(1, values) + minor(2, values)
        self.invoke(data, '0 1', '--target', 'binaural', reject=True)
        options = ('--filters', 'oar-direct', '--assume-au-offset')
        pcm = self.render(data, 'binaural', *options)
        self.assertEqual(len(pcm), 120 * EARS.size)
        self.assertGreater(max(abs(left) for left, _ in EARS.iter_unpack(pcm)), 1e-4)
        self.check_ranges(data, pcm, 2, [(119, 1), (39, 42), (0, 120)],
                          '--target', 'binaural', *options, '--interval', '40')

    def test_virtual_speaker_history(self):
        # The 12 speaker bursts and their signed mix end at frame 520.
        # The checkpoint there receives silence for the entire replay.
        data, planes = speaker_sweep()
        pcm = self.render(data, 'binaural')
        silent = len(planes[0]) - 520
        residual = pcm[520 * EARS.size:]
        self.assertGreater(max(abs(x) for row in EARS.iter_unpack(residual) for x in row), 1e-4)
        stats = self.check_ranges(data, pcm, 2, [(520, silent)], '--target', 'binaural', '--interval', '520')
        self.assertEqual(stats['preroll_frames'], 0)

    def test_filter_history_and_clock_wraps(self):
        data = stream()
        # Round 8821 up to 221 AUs. The first checkpoint is past the
        # longest filter, and checkpoints 15 and 17 land eight samples
        # before and after a 256-frame block boundary, respectively.
        period = 8840
        cuts = [(FRAMES - 1, 1), (15 * period, 513), (period - 1, 257),
                (17 * period, 1031), (period, 517), (38440, 1541), (0, 256)]
        cuts += [(WRAP + i * 65536 - 11, 617) for i in reversed(range(4))]
        cuts += [(FRAMES - 512, 512), (15 * period, 513)]
        for filters in FILTERS:
            with self.subTest(filters=filters):
                pcm = self.render(data, 'binaural', '--filters', filters)
                self.assertEqual(len(pcm), FRAMES * EARS.size)
                stats = self.check_ranges(data, pcm, 2, cuts, '--target', 'binaural',
                                          '--filters', filters, '--interval', '8821')
                self.assertEqual(stats['sample_rate'], 48000)
                self.assertEqual(stats['preroll_frames'], sum(start % period for start, _ in cuts))
                self.assertLess(stats['bytes_read'], len(data))

    def test_filter_selection(self):
        data = timeline()
        for mode, name in [(('--target', 'binaural'), 'unknown'), (('--target', '5.1'), 'oar-direct'),
                           (('--presentation', '3'), 'oar-ambient')]:
            with self.subTest(mode=mode, filters=name):
                self.invoke(data, '0 1', *mode, '--filters', name, reject=True)


if __name__ == '__main__':
    BinauralSeekTests.seek = sys.argv.pop(1)
    BinauralSeekTests.exe = sys.argv.pop(1)
    unittest.main()

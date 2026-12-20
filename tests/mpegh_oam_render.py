# SPDX-License-Identifier: Apache-2.0
"""Check MPEG-H mixed beds and point objects against direct cosine synthesis.

Run with the libooa path and the directory containing the ooa Python package.
"""
import sys
import unittest

from fixtures import mpegh_bed as bed, mpegh_oam as oam
from fixtures.mpegh_fd import N, align


# CICP 19 carries the rear pair before the side pair. The renderer puts sides first.
LAYOUTS = ((2, '2.0', range(2)), (6, '5.1', range(6)), (12, '7.1', range(8)),
           (16, '5.1.4', range(10)), (19, '7.1.4', (0, 1, 2, 3, 6, 7, 4, 5, 8, 9, 10, 11)))


def decode(cicp, count):
    # The first AU holds X at L, Y at R. The second exchanges them
    # over 1024 samples while changing both gains and coded radii.
    targets = (((20, 0, 6, 32), (-20, 0, 0, 20)), ((-20, 0, 0, 8), (20, 0, 6, 32)))
    options = dict(bed_cicp=cicp, sequence='S' * count)
    config = oam.config(step=N, **options)
    raw = [oam.au(i, align(oam.intra(points[:count])), **options) for i, points in enumerate(targets)]
    with library.mpegh_reader(objects=True, input_mode='access_unit', raw_config=config) as reader:
        first, second = reader.decode(raw)
    return first, second


def reference(dry, count, slots):
    for k, sample in enumerate(dry):
        x, y = sample[-2:]
        t = max(0, k + 1 - N) / N
        row = [sample[s] for s in slots]
        row[0] += (1-t)*x
        row[1] += t*x*10**(-12/20)
        if count == 2:
            row[0] += t*y
            row[1] += (1-t)*y*10**(-6/20)
        yield row


class MixedObjects(unittest.TestCase):
    def test_speaker_feeds(self):
        peak = samples = 0
        for cicp, layout, slots in LAYOUTS:
            dry = oam.reference(bed_cicp=cicp)
            for count in (1, 2):
                with self.subTest(layout=layout, objects=count), \
                        library.renderer(layout, sample_rate=48000) as renderer:
                    expected = reference(dry, count, slots)
                    for i, block in enumerate(decode(cicp, count)):
                        self.assertEqual((block.speakers, block.object_count), (bed.LAYOUTS[cicp], count))
                        out = renderer.process(block.scene())
                        self.assertEqual((out.start_sample, out.sample_count, out.delay_samples, len(out.planes)),
                                         (i*N, N, 0, len(slots)))
                        # Only L/R receive objects. All other feeds, including LFE
                        # and every height, retain their samples after reordering.
                        for ch in range(2, len(slots)):
                            self.assertEqual(out.planes[ch], block.pcm[slots[ch]::block.channels])
                        for n in range(N):
                            for ch, value in enumerate(next(expected)):
                                error = abs(out.planes[ch][n] - value)
                                self.assertLess(error, 5e-8, f'sample {i*N+n}, channel {ch}')
                                peak = max(peak, error)
                                samples += 1
        print(f'{samples} samples, max absolute error {peak:.9g}')


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])

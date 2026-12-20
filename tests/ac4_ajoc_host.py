# SPDX-License-Identifier: Apache-2.0
"""A-JOC downmix and reconstructed signals through the versioned AC-4 reader."""
import argparse
import sys
import unittest

from ac4_ajoc_cli import check_pcm, frame, program
from ac4_host import protected
from ac4_objects_cli import frame as direct_frame
from ac4_surround_cli import SPEAKERS, frame as channel_frame


class AjocCore(unittest.TestCase):
    def test_distinct_presentations(self):
        packet = frame(3, 0)
        for options in ({}, {'seven_channels': True}, {'direct_objects': True, 'bind_oamd': True}):
            with self.subTest(options=options), library.ac4_reader(**options) as reader:
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(packet)
                self.assertEqual(failure.exception.status_name, 'unsupported')
        with library.ac4_reader(ajoc='core') as reader:
            for other in (channel_frame(3, 0), direct_frame(5, 0)):
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(other)
                self.assertEqual(failure.exception.status_name, 'unsupported')
                reader.reset()
            used, block = reader.push(packet)
            self.assertEqual((used, block.epoch, block.speakers), (len(packet), 2, SPEAKERS[3]))
            self.assertIs(reader.finish(), ooa.END)

    def test_downmix_clock_and_interleaving(self):
        # The 5.1 stream carries raw AUs at 30000/1001 fps. Its final
        # interval and LFE samples are delivered by finish.
        for mode, index, input_mode in ((3, 13, 'byte_stream'), (4, 3, 'access_unit')):
            with self.subTest(mode=mode):
                packets = program(mode, index)
                if input_mode == 'access_unit':
                    packets = [packet[4:] for packet in packets]
                    edges = (0, 1601, 3203, 4804, 6406, 8008)
                else:
                    packets = [protected(packet) for packet in packets]
                    edges = range(0, 6 * 2048, 2048)
                with library.ac4_reader(ajoc='core', input_mode=input_mode) as reader:
                    blocks = list(reader.decode(packets))
                    reader.reset(epoch=0)
                    chunks = packets
                    if input_mode == 'byte_stream':
                        stream = b''.join(packets)
                        chunks = (stream[i:i+7] for i in range(0, len(stream), 7))
                    self.assertEqual(list(reader.decode(chunks, preroll=2)), blocks[2:])
                self.assertEqual(len(blocks), len(packets))
                offset = 0
                for i, block in enumerate(blocks):
                    self.assertEqual((block.access_unit, block.sequence_counter, block.lookahead_access_units),
                                     (i, i, int(index != 13)))
                    self.assertEqual((block.source_byte_offset, block.source_bytes), (offset, len(packets[i])))
                    self.assertEqual((block.start_sample, block.frames), (edges[i], edges[i+1] - edges[i]))
                    self.assertEqual((block.channel_mode, block.speakers), (mode, SPEAKERS[mode]))
                    self.assertEqual((block.channels, block.object_count), (len(SPEAKERS[mode]), 0))
                    self.assertFalse(block.oamd_bound)
                    self.assertEqual(block.object_updates, ())
                    offset += block.source_bytes
                check_pcm(self, mode, index, [sample for block in blocks for sample in block.pcm])


class AjocObjects(unittest.TestCase):
    def test_lfe_and_resampling_require_core(self):
        # These AUs have a supported static downmix. An explicit request
        # for object signals must reject both without falling back to it.
        with library.ac4_reader(ajoc='objects') as reader:
            for packet in (frame(4, 0), frame(3, 0, index=3)):
                with self.assertRaises(ooa.Error) as failure:
                    reader.push(packet)
                self.assertEqual(failure.exception.status_name, 'unsupported')
                reader.reset()

    def test_update_clock_and_drain(self):
        # Distinct presentation levels, byte ranges and event times identify
        # each queued AU, including the last one after QMF synthesis.
        times = (0, 33, None, 2047)
        packets = [frame(3, i, sample_offset=t, dialnorm=92+i) if t is not None else
                   frame(3, i, independent=False, dialnorm=92+i, update_fields=[(1, 1), (0, 1), (0, 3)])
                   for i, t in enumerate(times)]
        packets[1] = protected(packets[1])
        with library.ac4_reader(ajoc='objects', epoch=7) as reader:
            stream = b''.join(packets)
            self.assertEqual(reader.push(stream), (len(packets[0]), None))
            blocks = []
            for packet in packets[1:]:
                used, block = reader.push(packet)
                self.assertEqual(used, len(packet))
                blocks.append(block)
            blocks.append(reader.finish())
            self.assertIs(reader.finish(), ooa.END)
            reader.reset(epoch=7)
            chunks = (stream[i:i+3] for i in range(0, len(stream), 3))
            self.assertEqual(list(reader.decode(chunks)), blocks)

        offset = 0
        for i, block in enumerate(blocks):
            self.assertEqual((block.epoch, block.access_unit, block.sequence_counter), (7, i, i))
            self.assertEqual(block.independent, times[i] is not None)
            self.assertEqual((block.source_byte_offset, block.source_bytes), (offset, len(packets[i])))
            self.assertEqual((block.sample_rate, block.frame_rate_index, block.lookahead_access_units), (48000, 13, 1))
            self.assertEqual((block.start_sample, block.frames, block.input_dialnorm_dbfs), (2048*i, 2048, -(92+i)/4))
            self.assertEqual((block.channel_mode, block.speakers, block.channels, block.object_count),
                             (0xffffffff, (), 6, 6))
            self.assertEqual(len(block.pcm), block.frames * block.channels)
            # Matrix row 5 subtracts R from L before the synthesis bank.
            # The identity holds over AU boundaries and the drained tail.
            self.assertTrue(any(block.pcm[5::6]))
            for left, right, difference in zip(block.pcm[::6], block.pcm[1::6], block.pcm[5::6]):
                self.assertAlmostEqual(difference, left - right, delta=2e-8)
            self.assertTrue(block.oamd_bound)
            indices = [] if times[i] is None else list(range(6))
            self.assertEqual([u.signal_index for u in block.object_updates], indices)
            for u in block.object_updates:
                self.assertEqual((u.sample_offset, u.ramp_samples, u.active), (times[i], 0, True))
                self.assertEqual((u.gain, u.priority, u.x, u.y, u.z), (1., 1., 3*u.signal_index/62, .5, 0.))
            offset += block.source_bytes

    def test_bound_signals_are_pre_gain(self):
        # Object 0 at front top left (-6 dB), 1–15 inactive, 16 at rear
        # right (unity). The dry signals stay intact through the C ABI.
        fields = [(1, 1), (0, 1), (1, 3), (0, 6), (0, 2)]
        fields += [(0, 1), (0, 3), (20, 6), (0, 6), (0, 6), (1, 1), (15, 4), (3, 2), (0, 1)]
        fields += [(0b10, 2)] * 15 + [(0b01, 2), (62, 6), (62, 6), (0, 5), (3, 2), (0, 1)]
        with library.ac4_reader(ajoc='objects') as reader:
            block, = reader.decode([frame(3, 0, objects=17, compat=3, update_fields=fields)])
            reader.reset()
            reference, = reader.decode([frame(3, 0, objects=17, compat=3)])
        self.assertEqual(block.object_count, 17)
        self.assertEqual(block.pcm, reference.pcm)
        self.assertTrue(any(block.pcm[::17]) and any(block.pcm[16::17]))
        self.assertEqual([u.signal_index for u in block.object_updates if u.active], [0, 16])
        self.assertAlmostEqual(block.object_updates[0].gain, 10**(-6/20))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            rendered, = render_objects(library, [block], layout='5.1.4')
            self.assertEqual((rendered.sample_count, len(rendered.planes)), (2048, 10))
            for ch, plane in enumerate(rendered.planes):
                if ch == 6:
                    for actual, dry in zip(plane, block.pcm[::17]):
                        self.assertAlmostEqual(actual, dry * 10**(-6/20), delta=2e-8)
                elif ch == 5:
                    self.assertEqual(plane, block.pcm[16::17])
                else:
                    self.assertFalse(any(plane))

    def test_pending_error_and_reset(self):
        first = frame(3, 0)[4:]
        truncated = frame(3, 1, update_fields=[(1, 1), (0, 1), (1, 3)])[4:]
        with library.ac4_reader(ajoc='objects', input_mode='access_unit', epoch=42) as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            with self.assertRaises(ooa.Error) as failure:
                reader.push(truncated)
            self.assertEqual(failure.exception.status_name, 'corrupt')
            d = failure.exception.diagnostic
            self.assertEqual((d['stage'], d['byte'], d['access_unit'], d['epoch']), ('oamd', len(first), 1, 42))
            with self.assertRaises(ooa.Error) as retry:
                reader.finish()
            self.assertEqual(retry.exception.diagnostic, d)
            reader.reset()
            recovered, = reader.decode([first])
        with library.ac4_reader(ajoc='objects', input_mode='access_unit', epoch=43) as clean:
            expected, = clean.decode([first])
        self.assertEqual(recovered, expected)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library')
    parser.add_argument('python_dir')
    parser.add_argument('--objects', action='store_true')
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa
    library = ooa.Library(args.library)
    unittest.main(argv=sys.argv[:1], defaultTest=None if args.objects else 'AjocCore')

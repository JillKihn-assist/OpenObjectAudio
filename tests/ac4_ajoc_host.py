# SPDX-License-Identifier: Apache-2.0
"""A-JOC downmix and reconstructed signals through the versioned AC-4 reader."""
import argparse
from array import array
from dataclasses import replace
import sys
import unittest

from ac4_ajoc_cli import check_pcm, frame, program
from ac4_host import protected
from ac4_objects_cli import frame as direct_frame
from ac4_surround_cli import SPEAKERS, frame as channel_frame
from fixtures.ac4_wet import matrix, wet_program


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
    def test_wet_selection_and_history(self):
        packets = wet_program()
        with library.ac4_reader(ajoc='objects') as reader:
            with self.assertRaises(ooa.Error) as failure:
                reader.push(packets[0])
            self.assertEqual(failure.exception.status_name, 'unsupported')
            reader.reset(epoch=9)
            dry = list(reader.decode(program(3)))

        if library.abi < (1, 66):
            return
        with library.ac4_reader(ajoc='wet', epoch=9) as reader:
            stream = b''.join(packets)
            blocks = list(reader.decode(stream[i:i+7] for i in range(0, len(stream), 7)))
            reader.reset(epoch=9)
            self.assertEqual(list(reader.decode(packets, preroll=2)), blocks[2:])
            reader.reset(epoch=9)
            self.assertEqual(list(reader.decode(program(3))), dry)

        self.assertEqual(len(blocks), len(packets))
        for i, block in enumerate(blocks):
            self.assertEqual((block.epoch, block.access_unit, block.sequence_counter), (9, i, i))
            self.assertEqual((block.source_byte_offset, block.source_bytes),
                             (sum(map(len, packets[:i])), len(packets[i])))
            self.assertEqual((block.start_sample, block.frames, block.sample_rate), (2048*i, 2048, 48000))
            self.assertEqual((block.independent, block.lookahead_access_units), (i % 2 == 0, 1))
            self.assertEqual((block.object_count, block.channels, block.speakers, len(block.pcm)), (3, 3, (), 6144))
            self.assertFalse(block.lfe_first)
            self.assertTrue(block.oamd_bound)
            self.assertEqual([(u.signal_index, u.sample_offset) for u in block.object_updates],
                             [(j, 33*i) for j in range(3)])
        # Object 2 has no dry path. Seven QMF delay slots less the 289-sample
        # crop and the zero first synthesis tap put its onset at sample 160.
        wet = blocks[0].pcm[2::3]
        self.assertEqual(next(i for i, sample in enumerate(wet) if sample), 160)
        self.assertGreater(max(map(abs, wet)), 1e-5)

    def test_wet_gain_through_empty_update_and_drain(self):
        if library.abi < (1, 66):
            self.skipTest('wet reconstruction requires ABI 1.66')
        # Activate the pure wet row at top front left with -6 dB gain.
        fields = [(1, 1), (0, 1), (1, 3), (0, 6), (0, 2), (0b10, 2), (0b10, 2)]
        fields += [(0, 1), (0, 3), (20, 6), (0, 6), (0, 6), (1, 1), (15, 4), (3, 2), (0, 1)]
        first = frame(3, 0, objects=3, matrix=matrix(0), update_fields=fields)[4:]
        second = frame(3, 1, objects=3, matrix=matrix(1), independent=False,
                       update_fields=[(1, 1), (0, 1), (0, 3)])[4:]
        with library.ac4_reader(ajoc='wet', input_mode='access_unit') as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            used, head = reader.push(second)
            self.assertEqual(used, len(second))
            tail = reader.finish()
            self.assertIs(reader.finish(), ooa.END)
        self.assertEqual([u.signal_index for u in head.object_updates if u.active], [2])
        self.assertEqual((tail.start_sample, tail.oamd_bound, tail.object_updates), (2048, True, ()))
        self.assertTrue(any(head.pcm[2::3]) and any(tail.pcm[2::3]))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            outputs = list(render_objects(library, [head, tail], layout='5.1.4'))
            self.assertEqual(len(outputs), 2)
            for block, output in zip((head, tail), outputs):
                self.assertEqual((output.start_sample, output.sample_count, len(output.planes)),
                                 (block.start_sample, 2048, 10))
                for ch, plane in enumerate(output.planes):
                    if ch == 6:
                        for actual, wet in zip(plane, block.pcm[2::3]):
                            self.assertAlmostEqual(actual, wet * 10**(-6/20), delta=2e-8)
                    else:
                        self.assertFalse(any(plane))

    def test_wet_lfe_identity_and_routing(self):
        if library.abi < (1, 66):
            self.skipTest('A-JOC LFE reconstruction requires ABI 1.66')
        with library.ac4_reader(ajoc='wet') as reader:
            blocks = list(reader.decode(wet_program(lfe=True)))
            reader.reset()
            plain = list(reader.decode(wet_program()))
        self.assertEqual((len(blocks), len(plain)), (5, 5))
        for i, (block, points) in enumerate(zip(blocks, plain)):
            self.assertEqual((block.channel_mode, block.lfe_first, block.speakers), (0xfffffffe, True, ()))
            self.assertEqual((block.object_count, block.channels, block.start_sample), (4, 4, i*2048))
            self.assertTrue(any(block.pcm[::4]))
            self.assertEqual([(u.signal_index, u.sample_offset) for u in block.object_updates],
                             [(j, i*33) for j in range(4)])
            for ch in range(3):
                self.assertEqual(block.pcm[ch+1::4], points.pcm[ch::3])
                self.assertEqual(block.object_updates[ch+1], replace(points.object_updates[ch], signal_index=ch+1))
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            for layout, width in (('2.0', 2), ('5.1', 6), ('7.1', 8), ('5.1.4', 10)):
                with self.subTest(layout=layout):
                    outputs = list(render_objects(library, blocks, layout=layout))
                    reference = list(render_objects(library, plain, layout=layout))
                    self.assertEqual((len(outputs), len(reference)), (5, 5))
                    for block, out, ref in zip(blocks, outputs, reference):
                        self.assertEqual(len(out.planes), width)
                        for ch, plane in enumerate(out.planes):
                            self.assertEqual(plane, block.pcm[::4] if ch == 3 else ref.planes[ch])
            # Same width and epoch, but signal 0 changes from LFE to a point.
            with library.ac4_reader(ajoc='objects') as reader:
                four_points = list(reader.decode(program(3, objects=4)))
            with self.assertRaises(ValueError):
                list(render_objects(library, [blocks[0], four_points[1]], layout='5.1'))

    def test_lfe_ramp_interruption(self):
        if library.abi < (1, 66):
            self.skipTest('A-JOC LFE reconstruction requires ABI 1.66')
        # LFE rises to -6 dB over 512 samples starting at 2016. The next AU
        # interrupts the rise at sample 2080. All full-band points stay off.
        rise = [(1, 1), (0, 1), (1, 3), (63, 6), (1, 2), (0, 4), (20, 6), (0, 1)] + [(2, 2)]*3
        fall = [(1, 1), (0, 1), (1, 3), (1, 6), (1, 2)] + [(2, 2)]*4
        with library.ac4_reader(ajoc='wet') as reader:
            head, tail = reader.decode([frame(4, 0, objects=3, update_fields=rise),
                                        frame(4, 1, objects=3, independent=False, update_fields=fall)])
        self.assertEqual([u.signal_index for u in head.object_updates if u.active], [0])
        self.assertAlmostEqual(head.object_updates[0].gain, 10**(-6/20))
        self.assertFalse(tail.object_updates[0].active)
        if library.can_render_adm_allocentric():
            from ooa.ac4_scene import render_objects
            # Probe both sides of every edge with signed impulses.
            probes = array('f', [0]) * (4096*4)
            for edge in (2016, 2048, 2080, 2592):
                probes[4*(edge-1)], probes[4*edge] = 1, -1
            blocks = [replace(head, pcm=probes[:8192]), replace(tail, pcm=probes[8192:])]
            for layout, width in (('2.0', 2), ('5.1.2', 8), ('7.1.4', 12)):
                with self.subTest(layout=layout):
                    output = list(render_objects(library, blocks, layout=layout))
                    self.assertEqual(len(output), 2)
                    for block in output:
                        self.assertEqual((len(block.planes), block.sample_count), (width, 2048))
                        for ch, plane in enumerate(block.planes):
                            if ch != 3:
                                self.assertFalse(any(plane))
                                continue
                            for n, value in enumerate(plane, block.start_sample):
                                a = max(0, min(64, n-2016+1)) / 513
                                b = max(0, min(513, n-2080+1)) / 513
                                self.assertAlmostEqual(value, probes[4*n] * 10**(-6/20) * a * (1-b), delta=1e-8)

    def test_dry_only_rejects_lfe_and_resampling(self):
        # Both have a supported static downmix. The dry 5.0 profile must
        # reject these AUs without falling back to speaker channels.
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

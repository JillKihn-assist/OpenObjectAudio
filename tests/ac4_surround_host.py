# SPDX-License-Identifier: Apache-2.0
"""AC-4 surround PCM, opt-in and stream lifetime across the Python host ABI."""
import sys
import unittest

from ac4_surround_cli import SPEAKERS, check_pcm, coded_audio, frame, program


class SurroundHost(unittest.TestCase):
    def test_stereo_contract_and_presentation_limits(self):
        # A reader created with the ABI 1.61 defaults must never deliver
        # more than two channels, even when linked to a newer library.
        for mode in (3, 4):
            with library.ac4_reader() as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(frame(mode, 1))
                self.assertEqual(failed.exception.status_name, 'unsupported')
            with library.ac4_reader(multichannel=True) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(frame(mode, 1, compat=0))
                self.assertEqual(failed.exception.status_name, 'corrupt')
                self.assertIn('md_compat', failed.exception.diagnostic['message'])
        with library.ac4_reader(multichannel=True) as reader:
            with self.assertRaises(ooa.Error) as failed:
                reader.push(frame(2, 1, 1, compat=2))
            self.assertEqual(failed.exception.status_name, 'unsupported')
            self.assertIn('3.0', failed.exception.diagnostic['message'])

    def test_interleaving_and_history(self):
        for mode in (3, 4):
            stream = b''.join(program(mode))
            with library.ac4_reader(multichannel=True) as reader:
                blocks = list(reader.decode([stream]))
                reader.reset(epoch=0)
                chunks = (stream[i:i+7] for i in range(0, len(stream), 7))
                self.assertEqual(list(reader.decode(chunks, preroll=2)), blocks[2:])
            # Python retains the interleaved samples after reset and close.
            self.assertEqual(len(blocks), 5)
            for i, block in enumerate(blocks):
                self.assertEqual(block.channel_mode, mode)
                self.assertEqual((block.speakers, block.channels), (SPEAKERS[mode], len(SPEAKERS[mode])))
                self.assertEqual((block.start_sample, block.frames, len(block.pcm)),
                                 (2048*i, 2048, 2048*block.channels))
            check_pcm(self, mode, 13, [x for block in blocks for x in block.pcm])

    def test_fractional_clock_and_drain(self):
        # Raw AUs, 30000/1001 fps. A pending 5.1 block must retain its
        # own sample interval and source range as the next AU is decoded.
        raw = [packet[4:] for packet in program(4, 3)]
        with library.ac4_reader(multichannel=True, input_mode='access_unit') as reader:
            self.assertEqual(reader.push(raw[0]), (len(raw[0]), None))
            blocks = []
            for packet in raw[1:]:
                used, block = reader.push(packet)
                self.assertEqual(used, len(packet))
                blocks.append(block)
            blocks.append(reader.finish())
            self.assertIs(reader.finish(), ooa.END)
        edges = (0, 1601, 3203, 4804, 6406, 8008)
        for i, block in enumerate(blocks):
            self.assertEqual((block.sequence_counter, block.access_unit, block.lookahead_access_units), (i, i, 1))
            self.assertEqual((block.source_byte_offset, block.source_bytes), (sum(map(len, raw[:i])), len(raw[i])))
            self.assertEqual((block.start_sample, block.frames, block.channels, block.speakers),
                             (edges[i], edges[i+1] - edges[i], 6, SPEAKERS[4]))
        check_pcm(self, 4, 3, [x for block in blocks for x in block.pcm])

    def test_pending_error_and_reset(self):
        # The bad AU is complete at the transport layer. Only its last
        # spectrum is short. No samples from the pending FIR may escape.
        first = frame(4, 1, index=3)
        bad = frame(4, 2, index=3, audio=coded_audio(4, 3, 3)[:-1])
        with library.ac4_reader(multichannel=True, epoch=27) as reader:
            self.assertEqual(reader.push(first), (len(first), None))
            with self.assertRaises(ooa.Error) as failed:
                reader.push(bad)
            self.assertEqual(failed.exception.status_name, 'corrupt')
            d = failed.exception.diagnostic
            self.assertEqual((d['stage'], d['byte'], d['access_unit'], d['epoch']), ('base', len(first), 1, 27))
            with self.assertRaises(ooa.Error) as retry:
                reader.finish()
            self.assertEqual(retry.exception.diagnostic, d)
            reader.reset()
            recovered, = reader.decode([frame(3, 1)])
            self.assertEqual((recovered.epoch, recovered.start_sample, recovered.speakers), (28, 0, SPEAKERS[3]))


class SevenChannelHost(unittest.TestCase):
    def setUp(self):
        if library.abi < (1, 63):
            self.skipTest('seven-channel opt-in requires ABI 1.63')

    def test_opt_in_and_layout_change(self):
        rear = frame(6, 1)
        wide = frame(8, 2)
        for multichannel in (False, True):
            with library.ac4_reader(multichannel=multichannel) as reader:
                with self.assertRaises(ooa.Error) as failed:
                    reader.push(rear)
                self.assertEqual(failed.exception.status_name, 'unsupported')
        with library.ac4_reader(seven_channels=True) as reader:
            _, first = reader.push(rear)
            # The width stays at eight, but the extra pair has moved.
            with self.assertRaises(ooa.Error) as failed:
                reader.push(wide)
            self.assertEqual(failed.exception.status_name, 'unsupported')
            self.assertEqual(failed.exception.diagnostic['byte'], len(rear))
            reader.reset()
            other, = reader.decode([wide])
            self.assertEqual((first.speakers, other.speakers), (SPEAKERS[6], SPEAKERS[8]))
            reader.reset()
            smaller, = reader.decode([frame(4, 1)])
            self.assertEqual(smaller.speakers, SPEAKERS[4])

    def test_channel_modes_and_drain(self):
        # Each extra pair is exercised with and without LFE. The 7.1
        # cases go through the resampler, including its final pending AU.
        for mode in range(5, 11):
            index = 13 if mode % 2 else 3
            with self.subTest(mode=mode), library.ac4_reader(input_mode='access_unit', seven_channels=True) as reader:
                raw = [p[4:] for p in program(mode, index)]
                blocks = list(reader.decode(raw))
                reader.reset(epoch=0)
                self.assertEqual(list(reader.decode(raw, preroll=2)), blocks[2:])
                self.assertEqual(len(blocks), len(raw))
                for block in blocks:
                    self.assertEqual((block.channel_mode, block.speakers), (mode, SPEAKERS[mode]))
                    self.assertEqual((block.channels, block.lookahead_access_units),
                                     (len(SPEAKERS[mode]), int(index != 13)))
                check_pcm(self, mode, index, [sample for block in blocks for sample in block.pcm])


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])

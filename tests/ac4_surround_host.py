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


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(sys.argv[1])
    sys.path.insert(0, sys.argv[2])
    import ooa
    library = ooa.Library(sys.argv[1])
    unittest.main(argv=sys.argv[:1])

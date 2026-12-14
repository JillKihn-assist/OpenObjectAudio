# SPDX-License-Identifier: Apache-2.0
"""Indexed container reads on the audible clock, including cuts inside laced Blocks."""
import struct
import sys
import unittest

from cli_tests import ebml, matroska_tracks, mkv_audio
from truehd_containers import access_units, matroska, mp4
from truehd_eight import surround
from truehd_fourth import evolution
from truehd_fragmented import fragment, initialization
from truehd_render import RAMP_64, points, timeline
from truehd_render_clock import stream
from truehd_seek import SeekCase


class ContainerSeekTests(SeekCase):
    def setUp(self):
        raw = timeline(last_extra=evolution(points('L', timing=RAMP_64), 16))
        self.units = access_units(raw)
        slots = b''.join(struct.pack('<3f', 64/512, -96/512, (32 + i//40)/512) for i in range(353))
        self.references = [(slots, 3, '--presentation', '3'), (self.render(raw), 6, '--target', '5.1')]

    def check(self, data, spans, ranges, *selection):
        for pcm, channels, mode, value in self.references:
            with self.subTest(mode=mode):
                stride = 4 * channels
                audible = b''.join(pcm[a*stride:b*stride] for a, b in spans)
                self.check_ranges(data, audible, channels, ranges, mode, value, *selection,
                                  '--interval', '80', '--max-checkpoints', '12')

    def test_laced_blocks(self):
        # Opposite cuts on adjacent Blocks remove [72, 216). A repeated
        # read crosses the hole after a backward seek through both ramps.
        u = self.units
        gap = matroska((0, u[:3], 1_000_000, 'xiph', 3), (3, u[3:8], -2_000_000, 'fixed', 4), (7, u[8], 0))
        self.check(gap, [(0, 72), (216, 353)], [(208, 1), (63, 40), (0, 56), (63, 40), (176, 33)])
        # Leading DiscardPadding overlaps CodecDelay. The next Block packs
        # three AUs in one packet and ends with seven codec padding samples.
        lead = matroska((0, u[:6], -1_000_000, 'ebml', 5), (5, b''.join(u[6:]), 0), delay=2_000_000)
        self.check(lead, [(96, 353)], [(140, 10), (240, 17), (0, 57), (144, 1), (140, 10)])

    def test_mapped_runs(self):
        # Discard one millisecond per two-AU Block. A single continuous
        # read must only restore one decoder and walk across all cuts.
        u = self.units
        data = matroska((0, u[0]+u[1], 1_000_000), (2, u[2]+u[3], 1_000_000),
                        (3, u[4]+u[5], 1_000_000), (5, b''.join(u[6:]), 0))
        pcm = self.references[1][0]
        result = self.check_ranges(data, b''.join(pcm[a*24:b*24] for a, b in
                                   [(0, 32), (80, 112), (160, 192), (240, 353)]),
                                   6, [(0, 209)], '--target', '5.1')
        self.assertEqual(result['preroll_frames'], 0)

        # Each cut here discards the final sample of an already decoded
        # AU. Even with one snapshot per AU, the read stays sequential.
        data = matroska(*[(round(5*i/6), unit, 20833) for i, unit in enumerate(u)])
        audible = b''.join(pcm[i*24:(i+39)*24] for i in range(0, 320, 40)) + pcm[320*24:]
        result = self.check_ranges(data, audible, 6, [(0, len(audible)//24)], '--target', '5.1',
                                   '--interval', '40')
        self.assertEqual(result['bytes_read'], sum(map(len, u)))

    def test_long_discarded_span(self):
        # Only the first and last Blocks survive. The second half of
        # this two-frame request can resume inside the omitted span.
        raw = stream(24 * 240)
        u = access_units(raw)
        data = matroska(*[(5*i, b''.join(u[6*i:6*i+6]), 5_000_000 if 0 < i < 23 else 0)
                           for i in range(24)])
        pcm = self.render(raw)
        audible = pcm[:240*24] + pcm[-240*24:]
        result = self.check_ranges(data, audible, 6, [(239, 2)], '--target', '5.1', '--interval', '2400')
        self.assertLess(result['bytes_read'], len(raw) // 2)

    def test_header_stripping_requires_demux(self):
        # The demuxer can restore a common prefix that has no byte range
        # in the stored Block. Such a track requires sequential decoding.
        raw = b''.join(self.units)
        encoding = ebml('6d80', ebml('6240', ebml('5034',
                        ebml('4254', b'\x03') + ebml('4255', raw[:2]))))
        data = matroska_tracks([mkv_audio(b'A_TRUEHD', channels=8) + encoding],
                               [(1, 0, raw[2:], 0)])
        self.assertEqual(self.render(data), self.references[1][0])
        self.invoke(data, '1 10', '--target', '5.1', reject=True)

    def test_selected_mp4_edit(self):
        short, u = [surround()], self.units
        plain = mp4((short, 48000, None, 40), (u, 90000, 72, 264))
        init = initialization(mp4((short, 48000, None, 0), (u, 48000, 72, 264)), tracks=2)
        # The first two AUs and the third lie on opposite sides of track 1's run.
        parts = [fragment(1, (2, 0, u[:2]), (1, 0, short), (2, None, u[2:3])),
                 fragment(2, (2, 120, u[3:6])), fragment(3, (2, 240, u[6:]))]
        for fragmented, data in ((False, plain), (True, init + b''.join(parts))):
            with self.subTest(fragmented=fragmented):
                # The two fragment boundaries are audible frames 48 and 168.
                self.check(data, [(72, 336)], [(263, 1), (45, 126), (0, 16), (45, 126)], '--stream', '1')
                row = struct.pack('<2f', 10 / 2**23, 20 / 2**23)
                self.check_ranges(data, row * 40, 2, [(39, 1), (0, 40)], '--stream', '0', '--presentation', '0')
                self.invoke(data, '0 1', '--presentation', '0', reject=True)
                self.invoke(data, '0 1\n263 2', '--stream', '1', '--target', '5.1', reject=True)


if __name__ == '__main__':
    ContainerSeekTests.seek = sys.argv.pop(1)
    ContainerSeekTests.exe = sys.argv.pop(1)
    unittest.main()

# SPDX-License-Identifier: Apache-2.0
"""Select PCM by exact movie and media times, independently of AU boundaries."""
from fractions import Fraction
from math import ceil
import sys
import unittest

import ac4_mono_cli as mono
from ac4_mp4 import bits, movie
from ac4_rate_cli import coded_frame
from ac4_surround_cli import program

CODED = ('--coded-stream', '1')
MOVIE = (*CODED, '--timeline', 'movie')


class Timeline(unittest.TestCase):
    run_file = mono.Mono.run_file

    def test_temporal_cuts_after_filtering(self):
        # 240 kHz track clock. Each 8008-tick AU spans 1601.6 samples.
        for channels in (1, 2, 6):
            packets = (program(4, 3) if channels == 6 else
                       [coded_frame(3, seq, channels == 2) for seq in range(5)])
            summary, pcm = self.run_file(b''.join(packets))
            stride = channels * 4
            self.assertEqual(len(pcm), 8008 * stride)
            for clock, start in ((1001, None), (90000, 2**42 + 13), (2**32-1, 1)):
                with self.subTest(channels=channels, clock=clock, start=start):
                    origin = start or 0
                    # Revisit and partially overlap source samples. Several
                    # cuts fit within a single resampler interval.
                    positions = [(17991, 17), (4, 45), (17991, 17), (8, 2), (18, 37), (30102, 10)]
                    edits, expected = [], bytearray()
                    for tick, span in positions:
                        duration = max(1, clock * span // 1000)
                        edits.append((duration, origin + tick))
                        first = Fraction(tick, 5)
                        end = first + Fraction(duration * 48000, clock)
                        expected += pcm[ceil(first)*stride:ceil(end)*stride]
                    data, _ = movie([p[4:] for p in packets], [8008]*5, edits=edits, start=start,
                                    edit_version=int(start is not None), movie_scale=clock,
                                    sync=[True, False, True, False, True] if channels == 6 else None)
                    self.assertEqual(self.run_file(data, *CODED), (summary, pcm))
                    result, output = self.run_file(data, *MOVIE)
                    self.assertEqual(output, expected)
                    self.assertEqual(result['frames'], len(expected) // stride)
                    self.assertEqual(result['decoded_access_units'], 5)
                    self.assertEqual(result['empty_edit_frames'], 0)

    def test_silence_and_reordered_edits(self):
        rate = 44100
        packets = [mono.frame(i, sign, rate) for i, sign in enumerate([1, -1, 0])]
        dsi = bits([(0, 11), (13, 4), (1, 9), (1, 1), (0, 42)])
        _, pcm = self.run_file(b''.join(packets))
        edits = [(3, -1), (2, 5001), (1, -1), (47, 91), (2, -1), (8, 53), (6, -1)]
        data, _ = movie([p[4:] for p in packets], [2048]*3, scale=rate, dsi=dsi, edits=edits, movie_scale=1000)
        elapsed = silent = 0
        expected = bytearray()
        for duration, start in edits:
            elapsed += duration
            count = ceil(Fraction(elapsed * rate, 1000)) - len(expected)//4
            if start == -1:
                silent += count
                expected += bytes(4*count)
            else:
                expected += pcm[4*start:4*(start+count)]
        result, output = self.run_file(data, *MOVIE)
        self.assertEqual(output, expected)
        self.assertEqual(result['empty_edit_frames'], silent)
        self.assertEqual(result['access_units'], 3)

    def test_rounded_media_end_before_gap(self):
        packet = mono.frame(0, 1, 44100)
        _, pcm = self.run_file(packet)
        dsi = bits([(0, 11), (13, 4), (1, 9), (1, 1), (0, 42)])
        data, _ = movie([packet[4:]], [2048], scale=44100, dsi=dsi,
                        edits=[(47, 0), (4, -1), (10, 0)], movie_scale=1000)
        result, output = self.run_file(data, *MOVIE)
        # Ceil(51 ms) is sample 2250 even though the first 47 ms end
        # 25 samples beyond the available PCM.
        self.assertEqual(result['frames'], 2691)
        self.assertEqual(result['empty_edit_frames'], 177)
        self.assertEqual(output, pcm + bytes(4 * (2250 - 2048)) + pcm[:441 * 4])

    def test_eight_channel_trailing_gap(self):
        packets = program(10, 3)
        _, pcm = self.run_file(b''.join(packets))
        dsi = bits([(0, 10), (1, 1), (3, 4), (1, 9), (1, 1), (0, 10), (4, 3), (0, 18), (10, 5), (0, 7)])
        # 240 kHz movie and media clocks. Span the first AU boundary,
        # then extend the edited timeline by exactly three 8-channel samples.
        edits = [(100, 7990), (15, -1)]
        data, _ = movie([p[4:] for p in packets], [8008] * 5, dsi=dsi, edits=edits,
                        sync=[True, False, True, False, True])
        report, output = self.run_file(data, *MOVIE)
        self.assertEqual((report['frames'], report['channels'], report['empty_edit_frames']), (23, 8, 3))
        self.assertEqual(output, pcm[1598 * 32:1618 * 32] + bytes(3 * 32))

    def test_fragment_offset_and_tail(self):
        packets = [coded_frame(3, i, False) for i in range(3)]
        frames = [p[4:] for p in packets]
        _, pcm = self.run_file(b''.join(packets))
        origin = 2**55 + 3
        for edits, first in (([], 0), ([(0, 0)], 0), ([(0, origin+8008)], 1602),
                             ([(24024, origin)], 0), ([(16016, origin+8008)], 1602)):
            with self.subTest(edits=edits):
                data, _ = movie(frames, [8008]*3, edits=edits, start=origin, edit_version=1)
                report, output = self.run_file(data, *MOVIE)
                self.assertEqual(output, pcm[first*4:])
                self.assertEqual(report['frames'], len(output)//4)
        raw, _ = movie(frames, [1601, 1602, 1601], edits=[(137, 1728)], scale=48000)
        self.assertEqual(self.run_file(raw, *MOVIE)[1], pcm[4*1728:4*1865])

    def test_repeated_fractional_tail(self):
        # Three AUs occupy 4804.8 samples. The last four media ticks are
        # a real interval but contribute no PCM after output quantization.
        packets = [coded_frame(3, i, True) for i in range(3)]
        _, pcm = self.run_file(b''.join(packets))
        frames = [p[4:] for p in packets]
        for tick in (24020, 24023):
            cuts = [(tick, 0), (24024 - tick, tick), (24024, 0)]
            data, _ = movie(frames, [8008]*3, edits=cuts)
            self.assertEqual(self.run_file(data, *MOVIE)[1], pcm + pcm)
        # Conversely, a nonzero initial phase can deliver 1602 samples
        # over a 1601-tick interval. An edit cannot begin at the track end.
        for cuts in ([(0, 1656)], [(45, 55), (0, 54)]):
            data, _ = movie([frames[1]], [1601], scale=48000, start=55, edits=cuts)
            self.run_file(data, *MOVIE, reject=True)

    def test_reject_unrepresentable_clock_and_missing_media(self):
        frames = [coded_frame(3, i, True)[4:] for i in range(5)]
        for edits in ([(1, -1)], [(9, -2)], [(24000, 20000)], [(111, 40040)], [(0, 8)],
                      [(2**64-1, 0)], [(2**63-1, -1), (48, 1)], [(2**63-1, 0)]):
            with self.subTest(edits=edits):
                data, _ = movie(frames, [8008]*5, edits=edits, edit_version=1)
                self.run_file(data, *MOVIE, reject=True)
        for edits in ([(100, 42)], [(0, 40100)], [(0, 58), (12, 16000)]):
            data, _ = movie(frames, [8008]*5, edits=edits, start=55)
            self.run_file(data, *MOVIE, reject=True)
        # The inspection/coded paths can report a drifting stts. Playback
        # can't map that drift unambiguously onto the decoder's sample grid.
        for cuts in ([], [(8005, 0)]):
            data, _ = movie(frames, [1601]*5, scale=48000, edits=cuts)
            self.assertEqual(self.run_file(data, *CODED)[0]['frames'], 8008)
            self.run_file(data, *MOVIE, reject=True)


if __name__ == '__main__':
    mono.TOOL = sys.argv.pop(1)
    unittest.main()

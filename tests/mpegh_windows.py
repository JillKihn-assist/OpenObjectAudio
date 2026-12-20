# SPDX-License-Identifier: Apache-2.0
"""Verify native FD window changes, edits and embedded overlap from authored spectra."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from fixtures.mpegh_fd import N, compare
from fixtures.mpegh_windows import FRAMES, UNITS, reference
from mpegh_fd_cli import MOVIE, TRACK, align, bits, roll_extension
from mpegh_mp4 import CFG, ROLL_CONFIG, ROLL_MHAC, SYNC, packet, wrap


def with_extension(index, extension='0'):
    # Preserve the independence flag and discard the original AU alignment.
    data = bits(FRAMES[index])
    end = UNITS[index][1][2]
    return align(data[0] + extension + data[1:end])


class Windows(unittest.TestCase):
    def decode(self, data, *options, reject=False):
        with tempfile.TemporaryDirectory() as tmp:
            source, target = Path(tmp) / 'source', Path(tmp) / 'out.f32le'
            source.write_bytes(data)
            result = subprocess.run([TOOL, 'decode', 'mpegh-fd', source, target, *options],
                                    capture_output=True)
            if reject:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(target.exists())
                return
            self.assertEqual(result.returncode, 0, result.stderr)
            return json.loads(result.stdout), target.read_bytes()

    def test_window_history_and_movie_cuts(self):
        audio = [packet(2, au) for au in FRAMES]
        expected = reference()
        report, pcm = self.decode(SYNC + CFG + b''.join(audio))
        self.assertEqual((report['access_units'], report['dependent_access_units']), (13, 10))
        compare(pcm, expected)

        # Repeated configs at independent AUs must keep the previous tail.
        # Select samples on both sides of a short slope and a long stop.
        sync = [bool(au[0] & 128) for au in FRAMES]
        track = [CFG + item if key else item for key, item in zip(sync, audio)]
        edits = [(130, 2*N + 447), (2*N + 1, 3*N - 1), (2*N, 9*N + 512)]
        samples = [s for duration, start in edits for s in expected[start:start + duration]]
        for timestamp in (None, 2**45):
            with self.subTest(timestamp=timestamp):
                cuts = [(duration, (timestamp or 0) + start) for duration, start in edits]
                movie, _ = wrap(*track, sync=sync, edits=cuts, start=timestamp,
                                edit_version=int(timestamp is not None))
                _, rendered = self.decode(movie, *MOVIE)
                compare(rendered, samples)

    def test_short_entry_with_embedded_overlap(self):
        # Cold entry with a long start or eight short windows as preroll.
        # The first 576 samples can depend on the hidden predecessor.
        for prior in (6, 10):
            with self.subTest(prior=prior):
                extension = roll_extension(ROLL_CONFIG, with_extension(prior))
                frames = [with_extension(10, extension), with_extension(11), with_extension(12)]
                movie, _ = wrap(*frames, codec=b'mha1', boxes=ROLL_MHAC, sync=[True, False, False])
                report, pcm = self.decode(movie, *TRACK)
                self.assertEqual((report['embedded_preroll_units'], report['access_units']), (1, 3))
                compare(pcm, reference([UNITS[prior], *UNITS[10:]])[N:])

    def test_short_payload_rejections(self):
        prefix = CFG + packet(2, FRAMES[6])
        data = bits(FRAMES[7])
        # AU 7 uses separate 4-bit band counts and a 7-bit grouping.
        # Both channels must fit the 14 bands at 48 kHz.
        for start in (8, 20):
            with self.subTest(start=start):
                bad = align(data[:start] + '1111' + data[start + 4:])
                self.decode(prefix + packet(2, bad), reject=True)
        # Cut in the final short window or append a byte after FAC.
        for bad in (FRAMES[7][:-1], FRAMES[7] + b'\0'):
            self.decode(prefix + packet(2, bad), reject=True)

        # The final scale on the right is five below the global gain.
        # Lower the gain so only the 112th scale falls below zero.
        prefix = CFG + b''.join(packet(2, au) for au in FRAMES[:3])
        data = bits(FRAMES[3])
        gain = UNITS[3][1][1]
        bad = align(data[:gain] + f'{4:08b}' + data[gain + 8:])
        self.decode(prefix + packet(2, bad), reject=True)


if __name__ == '__main__':
    TOOL = sys.argv.pop(1)
    unittest.main()

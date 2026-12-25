# SPDX-License-Identifier: Apache-2.0
"""Installed or build-tree C and Python hosts consuming authored, fragmented TrueHD."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from python_wrapper_tests import preload_sanitizer
from truehd_containers import access_units, mp4
from truehd_fragmented import fragment, initialization
from truehd_matrix import rate_vector
from truehd_render_clock import stream


class Host(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.raw = stream(4 * 40)
        a, b, c, d = cls.units = access_units(cls.raw)
        cls.init = initialization(mp4((cls.units, 10000, None, 0)))
        cls.first = fragment(1, (1, 0, [a[:1]]), default_duration=8)
        cls.second = fragment(2, (1, 8, [a[1:] + b, c, d]), durations=[8, 9, 8])
        cls.whole = fragment(1, (1, 0, cls.units), durations=[8, 8, 9, 8])

    def test_c_consumer(self):
        with tempfile.TemporaryDirectory() as root:
            for filename, data in [("init.mp4", self.init), ("first.m4s", self.first),
                                   ("second.m4s", self.second), ("reference.thd", self.raw)]:
                (Path(root) / filename).write_bytes(data)
            subprocess.run([host], cwd=root, check=True)

    def test_native_clocks_and_staged_retry(self):
        start = (1 << 32) + 100
        for code in (0, 1, 2, 8, 9, 10):
            frames = 40 << (code & 7)
            rate = (44100 if code & 8 else 48000) << (code & 7)
            raw, _ = rate_vector(code, frames)
            units = access_units(raw)
            init = initialization(mp4((units, rate, None, 0), rate=rate))
            media = fragment(1, (1, start, units), default_duration=frames)
            with self.subTest(rate=rate), library.truehd_feed(init, track_id=1) as feed:
                self.assertEqual((feed.format.sample_rate, feed.format.frames_per_au), (rate, frames))
                feed.schedule(1)
                feed.finish()
                first = feed.next_request()
                with self.assertRaises(ooa.Error) as short:
                    feed.deliver(first.ticket, media[:-1])
                self.assertEqual(short.exception.diagnostic["attempts_left"], 2)
                retry = feed.next_request()
                self.assertEqual(retry.attempt, 2)
                feed.deliver(retry.ticket, media)
                result = list(iter(feed.next_unit, None))
                self.assertEqual([u.decode_time for u in result], [start, start + frames])
                self.assertEqual(b"".join(u.data for u in result), raw)
                self.assertTrue(feed.finished)

    def test_reorder_and_stretch(self):
        with library.truehd_feed(self.init, window=2) as feed:
            self.assertEqual((feed.format.track_id, feed.format.timescale, feed.format.sample_rate), (1, 10000, 48000))
            key = (1 << 64) - 1
            feed.schedule(key)
            feed.schedule(7)
            feed.schedule(8, discontinuity=True)
            feed.finish()
            first, second = feed.next_request(), feed.next_request()
            self.assertIsNone(feed.next_request())
            feed.deliver(second.ticket, self.second)
            self.assertEqual(feed.deliver(second.ticket, self.second), "duplicate")
            self.assertIsNone(feed.next_unit())
            self.assertFalse(feed.finished)
            feed.deliver(first.ticket, self.first[:5], final=False)
            feed.deliver(first.ticket, memoryview(self.first)[5:], final=True)
            events = list(iter(feed.next_unit, None))
            self.assertFalse(feed.finished)
            self.assertEqual([u.decode_time for u in events], [0, 8, 16, 25])
            self.assertEqual([u.duration for u in events], [8, 8, 9, 8])
            self.assertEqual([u.segment for u in events], [key, 7, 7, 7])
            self.assertEqual(events[0].segment_offset, len(self.first) - 1)
            feed.deliver(feed.next_request().ticket, self.whole)
            replay = list(iter(feed.next_unit, None))
            self.assertTrue(feed.finished)
            self.assertEqual([u.stretch for u in replay], [1] * 4)
            self.assertEqual([u.stretch_start for u in replay], [True, False, False, False])
        self.assertEqual([u.data for u in events], list(self.units))
        self.assertEqual([u.data for u in replay], list(self.units))
        with self.assertRaises(ooa.ClosedError):
            feed.next_request()

    def test_exhaustion_and_replacement(self):
        with library.truehd_feed(self.init, max_attempts=2) as feed:
            feed.schedule(42)
            feed.finish()
            old = feed.next_request()
            feed.deliver(old.ticket, self.whole[:5], final=False)
            self.assertEqual(feed.fail(old.ticket), 1)
            retry = feed.next_request()
            self.assertEqual(retry.attempt, 2)
            self.assertEqual(feed.deliver(old.ticket, self.whole, final=True), "stale")
            with self.assertRaises(ooa.Error) as failed:
                feed.fail(retry.ticket)
            self.assertEqual(failed.exception.status_name, "io_error")
            with self.assertRaises(ooa.Error) as blocked:
                feed.next_unit()
            self.assertEqual(blocked.exception.diagnostic["segment"], 42)
            feed.drop_from(42)
            feed.schedule(42)
            feed.finish()
            feed.deliver(feed.next_request().ticket, self.whole)
            self.assertEqual(b"".join(u.data for u in iter(feed.next_unit, None)), self.raw)

    def test_truncated_prefix_and_reinit(self):
        with library.truehd_feed(self.init) as feed:
            feed.schedule(0)
            ticket = feed.next_request().ticket
            with self.assertRaises(ooa.Error):
                feed.initialize(b"bad")
            self.assertIsNone(feed.format)
            feed.initialize(self.init)
            feed.schedule(5)
            feed.finish()
            request = feed.next_request()
            self.assertEqual(feed.deliver(ticket, self.whole), "stale")
            feed.deliver(request.ticket, self.first)
            with self.assertRaises(ooa.Error) as truncated:
                feed.next_unit()
            self.assertEqual(truncated.exception.status_name, "corrupt")
            self.assertEqual(truncated.exception.diagnostic["byte"], len(self.first) - 1)
            feed.drop_from(5)
            feed.schedule(5)
            feed.schedule(6)
            feed.finish()
            for _ in range(2):
                feed.deliver(feed.next_request().ticket, self.whole)
            self.assertEqual(b"".join(u.data for u in iter(feed.next_unit, None)), self.raw)
            self.assertEqual(feed.duplicate_fragments, 1)


if __name__ == "__main__":
    host, dll, python_dir = sys.argv[1:4]
    preload_sanitizer(dll)
    del sys.argv[1:4]
    sys.path.insert(0, python_dir)
    import ooa
    library = ooa.Library(dll)
    unittest.main()

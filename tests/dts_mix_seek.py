# SPDX-License-Identifier: Apache-2.0
"""Seek a mixed-rate ExSS programme on the primary asset's edited PCM clock."""
import json
from pathlib import Path
import re
from struct import pack, unpack_from
import subprocess
import sys
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from fixtures.dts_embedded import alignment_parts, split
from fixtures.dts_mix import Direct, mix_au


# The first physical asset is a stereo Core in ExSS (construction 19).
DDTS = pack('>IIIBIHB', 48000, 0, 0, 24, 19 << 25 | 31 << 18, 2, 0x80)


class MixSeek(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([fixture, cls.root], check=True)
        cls.low = hd(cls.root / 'core-varying.dts', repeat=8).samples
        cls.high = hd(cls.root / 'ma-96000.dts', repeat=8).samples
        cls.raw = cls.root / 'mix.dts'
        cls.wave = cls.root / 'mix.wav'
        cls.schedule = cls.root / 'ranges.txt'

    def units(self, rate, count, period=1, preroll=False):
        low = alignment_parts(self.low[:count], period, kind=19, mix=True)
        high = alignment_parts(self.high[:count], period, rate=96000, buffered=preroll, mix=True)
        # Asset ID 0 sets the output rate. Keep the first physical
        # descriptor at 48 kHz for ddts, then alternate the wire order.
        voices, rates = ((low, high), (48000, 96000)) if rate == 48000 else ((high, low), (96000, 48000))
        return tuple(mix_au(pair, (None, Direct((61, 49, 55, 0)[i % 4])), rates=rates,
                            order=(0, 1) if rates[i % 2] == 48000 else (1, 0))
                     for i, pair in enumerate(zip(*voices)))

    def render(self, source, rate, target, options):
        cmd = [cli, 'render', source, '--dts-native-mix', '--presentation', '0', '--target', target,
               '--overwrite', '-o', self.wave, *options]
        proc = subprocess.run(cmd, capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, (cmd, proc.stderr))
        wave = self.wave.read_bytes()
        self.assertEqual(unpack_from('<HI', wave, wave.index(b'fmt ') + 10), (2, rate))
        report = rows(self.wave.with_suffix('.wav.jsonl').read_text(encoding='utf-8'))
        pcm = wav_payload(self.wave)
        self.assertEqual(len(pcm), report[-1]['exported_samples'] * 8)
        return pcm, report

    def compare(self, source, rate, decoded, boundary, *, options=(), target='2.0', expected=None, budget=32):
        pcm, sequential = self.render(source, rate, target, options)
        length = len(pcm) // 8
        if expected is None:
            self.assertEqual(length, decoded)
            self.assertTrue(any(pcm))
        else:
            self.assertTrue(pcm == expected, 'container edits differ from the raw programme')
        # Read the last sample, jump across a group or edit, force a full
        # replay, and return to the final filter history a second time.
        cuts = [(length - 1, 1), (boundary - 9, 35), (0, length), (length - 257, 257), (length - 1, 1)]
        self.schedule.write_text(''.join(f'{a} {n}\n' for a, n in cuts), encoding='ascii')
        actual, report = self.render(source, rate, target, (*options, '--ranges', self.schedule,
                                                           '--interval', '256', '--max-checkpoints', str(budget)))
        self.assertEqual((report[0]['decoded_samples'], report[0]['edited_samples']), (decoded, length))
        ahead = {44100: 72, 88200: 144, 48000: 40, 96000: 80}
        self.assertEqual(report[0]['exss_mix_lookahead_samples'], ahead[rate])
        self.assertLessEqual(report[-1]['checkpoints'], budget)
        for output in (sequential, report):
            segment, = (row for row in output if row['type'] == 'segment')
            self.assertEqual(segment.get('delay_samples', 0), 255 if target == 'binaural' else 0)
        requests = [row for row in report if row['type'] == 'range']
        self.assertEqual([(r['start'], r['count']) for r in requests], cuts)
        self.assertTrue(all(r['decoder_preroll_frames'] == 0 for r in requests))
        self.assertTrue(actual == b''.join(clip(pcm, a, a + n, 2) for a, n in cuts),
                        'range PCM differs from sequential rendering')
        return pcm, requests[0]

    def test_single_au_and_checkpoints(self):
        for rate in (48000, 96000):
            ticks = 512 * rate // 48000
            for count, budget in ((1, 1), (12, 3), (12, 32)):
                with self.subTest(rate=rate, count=count, budget=budget):
                    self.raw.write_bytes(b''.join(self.units(rate, count)))
                    _, last = self.compare(self.raw, rate, count * ticks, count * ticks // 2, budget=budget)
                    if count > 1:
                        self.assertGreater(last['checkpoint_frame'], 0)
                        self.assertLess(last['bytes_read'], self.raw.stat().st_size)

    def test_44100_group_boundaries(self):
        ma = hd(self.root / 'ma-88200.dts', repeat=4).samples
        low = alignment_parts(tuple(split(au)[0] for au in ma), 4, kind=19, rate=44100, mix=True)
        high = alignment_parts(ma, 2, rate=88200, mix=True)
        for voices, rates, ticks in (((low, high), (44100, 88200), 512), ((high, low), (88200, 44100), 1024)):
            units = tuple(mix_au(pair, (None, Direct(61)), clock=44100, rates=rates) for pair in zip(*voices))
            self.raw.write_bytes(b''.join(units))
            rate = rates[0]
            count = ticks * len(units)
            with self.subTest(rate=rate):
                full, _ = self.compare(self.raw, rate, count, ticks * 4)
                # The 44.1 kHz track delay rounds to one sample on the
                # 88.2 kHz output and zero on the 44.1 kHz output.
                mkv = self.root / 'clock.mkv'
                entry = mkv_entry(2, 44100, codec_delay_ns=8000)
                mkv.write_bytes(matroska_tracks([entry], [(1, 0, units, 0, 'ebml', None)]))
                first = 1 if rate == 88200 else 0
                self.compare(mkv, rate, count, ticks * 4 - first, expected=clip(full, first, count, 2))

    def test_split_core_and_preroll(self):
        # The first physical AU primes XLL inside a split Core. The
        # remaining intervals must retain their original group boundary.
        for rate, period in ((48000, 2), (96000, 4), (48000, 8)):
            with self.subTest(rate=rate, period=period):
                count = period * 3
                ticks = 512 * rate // 48000
                options = ('--dts-start-at-xll',)
                self.raw.write_bytes(b''.join(self.units(rate, count, period, preroll=True)))
                pcm, last = self.compare(self.raw, rate, (count - 1) * ticks, (period - 1) * ticks, options=options)
                self.assertGreaterEqual(last['checkpoint_frame'], (period - 1) * ticks)
                self.raw.write_bytes(b''.join(self.units(rate, count, preroll=True)))
                flat, _ = self.render(self.raw, rate, '2.0', options)
                self.assertTrue(pcm == flat, 'grouping changed the primed mix')

    def test_container_edits(self):
        count = 12
        edits = ((35, 660), (982, 534), (count * 512 - 1712, 1712))
        for rate in (48000, 96000):
            scale = rate // 48000
            decoded = (count - 1) * 512 * scale
            units = self.units(rate, count, period=4, preroll=True)
            self.raw.write_bytes(b''.join(units))
            options = ('--dts-start-at-xll',)
            full, _ = self.render(self.raw, rate, '2.0', options)
            self.assertEqual(len(full), decoded * 8)
            # The first packet straddles the preroll boundary. A trailing
            # 5 ms trim belongs to the group delivered by dts_finish.
            lace = (units[0] + units[1], *units[2:])
            mkv = self.root / 'mix.mkv'
            mkv.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, lace, 5_000_000, 'ebml', 128)]))
            with self.subTest(rate=rate, kind='mkv'):
                self.compare(mkv, rate, decoded, 1536 * scale, options=options,
                             expected=clip(full, 0, decoded - 240 * scale, 2))
            # MP4 media and movie clocks are 48 kHz for both programmes.
            # Preroll removes the first 512 ticks, cutting into edit 1.
            track = Track(units, 512, 48000, DDTS, 48000, edits, fourcc=b'dtsh')
            spans = [clip(full, max(0, start - 512) * scale, (start + n - 512) * scale, 2)
                     for start, n in edits]
            for fragmented in (False, True):
                with self.subTest(rate=rate, fragmented=fragmented):
                    path = self.root / 'mix.mp4'
                    path.write_bytes(movie(pcm_track(), track, movie_clock=48000, fragmented=fragmented,
                                           fragment_size=3)[0])
                    self.compare(path, rate, decoded, len(spans[0]) // 8, options=(*options, '--stream', '1'),
                                 expected=b''.join(spans))

    def test_binaural_tail(self):
        if not json.loads(subprocess.check_output([cli, 'capabilities']))['features']['scene_binaural']:
            self.skipTest('requires scene binaural rendering')
        self.raw.write_bytes(self.units(48000, 1)[0])
        self.compare(self.raw, 48000, 512, 256, target='binaural')
        # The final one-AU group releases an eight-AU frame. The last
        # 159 audible frames come from the renderer drain after the trim.
        units = tuple(au for period in (2, 4, 8, 1) for au in self.units(48000, period, period))
        self.raw.write_bytes(b''.join(units))
        full, _ = self.render(self.raw, 48000, 'binaural', ())
        path = self.root / 'ears.mkv'
        path.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 2_000_000, 'ebml', 160)]))
        self.compare(path, 48000, 15 * 512, 14 * 512, target='binaural',
                     expected=clip(full, 0, 15 * 512 - 96, 2))

    def test_failed_group_origin(self):
        # Scale 62 in the first fragment fails when the group closes.
        # The preceding complete group is still waiting for lookahead.
        low = alignment_parts(self.low[:2], 2, kind=19, mix=True)
        high = alignment_parts(self.high[:2], 2, rate=96000, mix=True)
        broken = tuple(mix_au(pair, (None, Direct(61 if i else 62)), rates=(48000, 96000))
                       for i, pair in enumerate(zip(low, high)))
        self.schedule.write_text('0 1\n', encoding='ascii')
        path = self.root / 'broken.mp4'
        out = self.root / 'broken.wav'
        for preroll in (False, True):
            with self.subTest(preroll=preroll):
                prefix = self.units(48000, 1 + preroll, preroll=preroll)
                track = Track(prefix + broken, 512, 48000, DDTS, fourcc=b'dtsh')
                data, offsets = movie(pcm_track(), track, movie_clock=48000, fragmented=True, fragment_size=1)
                path.write_bytes(data)
                cmd = [cli, 'render', path, '--dts-native-mix', '--stream', '1', '--presentation', '0',
                       '--target', '2.0', '--ranges', self.schedule, '-o', out]
                if preroll:
                    cmd.append('--dts-start-at-xll')
                proc = subprocess.run(cmd, capture_output=True, text=True)
                self.assertEqual(proc.returncode, 1, proc.stderr)
                location = re.search(r'AU at byte (\d+)', proc.stderr)
                self.assertIsNotNone(location, proc.stderr)
                self.assertEqual(int(location[1]), offsets[1][len(prefix)], proc.stderr)
                self.assertFalse(out.exists())


if __name__ == '__main__':
    cli, fixture = sys.argv[1:3]
    unittest.main(argv=[sys.argv[0], *sys.argv[3:]])

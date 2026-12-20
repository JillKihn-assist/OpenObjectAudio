# SPDX-License-Identifier: Apache-2.0
"""DTS-HD mix delivery on raw, laced and edited timelines."""
import argparse
from pathlib import Path
from struct import pack
import subprocess
import tempfile
import unittest

from cli_tests import matroska_tracks, wav_payload
from dts_express_container import mkv_entry, movie
from dts_exss_chain import substream
from dts_hd_mp4_cli import hd
from dts_mp4_cli import clip, rows
from dts_mp4_fixture import Track, pcm_track
from fixtures.dts_embedded import alignment_parts, omit_static
from fixtures.dts_mix import Direct, mix_au, stereo_mix, xll_parts


MIX = ('--dts-native-mix', '--presentation', '0')
START = '--dts-start-at-xll'


def mp4(units, edits, *, first_rate=48000, fragmented=False):
    # The first physical asset is either the Core or the standalone XLL.
    flags = (19 << 25 if first_rate == 48000 else 1 << 30 | 17 << 25) | 31 << 18
    ddts = pack('>IIIBIHB', first_rate, 0, 0, 24, flags, 2, 0x80)
    track = Track(units, 512, first_rate, ddts, 48000, edits, fourcc=b'dtsh')
    data, offsets = movie(pcm_track(), track, movie_clock=48000, fragmented=fragmented, fragment_size=1)
    return data, offsets[1]


class HostMix(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.root = Path(tmp.name)
        subprocess.run([args.fixture, cls.root], check=True)
        cls.low = hd(cls.root / 'core-varying.dts').samples
        data = (cls.root / 'xll-96.dts').read_bytes()
        n = len(data) // 3
        cls.high = tuple(data[i:i + n] for i in range(0, len(data), n))

    def invoke(self, *options, reject=False):
        result = subprocess.run([args.cli, *options], text=True, capture_output=True)
        self.assertEqual(result.returncode, int(reject), (options, result.stderr))
        return result.stderr if reject else rows(result.stdout)

    def reference(self, units, skip=0, drc=None):
        source, pcm = self.root / 'reference.dts', self.root / 'reference.f32'
        source.write_bytes(b''.join(units))
        pcm.unlink(missing_ok=True)
        command = [args.streams, 'decode', 'dts-mix', source, pcm, '--presentation', '0']
        if skip:
            command += ['--preroll', str(skip)]
        if drc is not None:
            command += ['--mix-drc', str(drc)]
        result = subprocess.run(command, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = pcm.read_bytes()
        self.assertTrue(any(data))
        return data

    def render(self, path, expected, *options):
        dst = self.root / 'export.wav'
        self.invoke('render', path, *MIX, *options, '--target', '2.0', '--overwrite', '-o', dst)
        actual = wav_payload(dst)
        self.assertEqual(len(actual), len(expected))
        self.assertTrue(actual == expected, 'PCM differs from the selected intervals of the continuous mix')
        report = rows(dst.with_suffix('.wav.jsonl').read_text(encoding='utf-8'))
        self.assertEqual(report[-1]['exported_samples'], len(expected) // 8)
        return report

    def inspect(self, path, units, rate, *options, skip=0, groups=None, offsets=None, resampled=True):
        header, *frames, end = self.invoke('inspect', path, *MIX, *options)
        count = 512 * rate // 48000
        if skip:
            self.assertEqual((header['xll_preroll_aus'], header['xll_preroll_samples']), (skip, skip * count))
        self.assertEqual(header['sample_rate'], rate)
        lookahead = rate // 1200 if resampled else 0
        self.assertEqual(header['exss_mix_lookahead_samples'], lookahead)
        if offsets is None:
            offsets = [sum(map(len, units[:i])) for i in range(len(units))]
        if groups is None:
            groups = (1,) * (len(units) - skip)
        self.assertEqual((len(frames), end['frames']), (len(groups), len(groups)))
        i = skip
        for frame, n in zip(frames, groups):
            self.assertEqual((frame['au'], frame['source_byte'], frame['access_unit_bytes']),
                             (i, offsets[i], sum(map(len, units[i:i + n]))))
            self.assertEqual((frame['start_sample'], frame['sample_count'], frame['sample_rate']),
                             (i * count, n * count, rate))
            self.assertEqual(frame['exss_mix_lookahead_samples'], lookahead)
            self.assertEqual(frame.get('exss_core_aus', 1), n)
            i += n
        self.assertEqual(i, len(units))
        return frames

    def voices(self, rate):
        fast = xll_parts(self.high, kind=17, buffered=False)
        sources = (self.low, fast) if rate == 48000 else (fast, self.low)
        # The first physical asset uses the other clock. AU 1 swaps order.
        return tuple(mix_au(pair, (None, Direct(61 if i == 0 else 49)), rates=(rate, 144000 - rate),
                            order=(1 - i % 2, i % 2), drc=(103, 139))
                     for i, pair in enumerate(zip(*sources)))

    def test_raw_and_drain(self):
        caps, = self.invoke('capabilities')
        self.assertTrue(caps['dts_exss_mix_resample'])
        src = self.root / 'mix.dts'
        for rate in (48000, 96000):
            # One AU is returned by finish alone. The long case also
            # crosses several byte-stream reads in the middle of payloads.
            for units in (self.voices(rate)[:1], self.voices(rate) * 4):
                with self.subTest(rate=rate, aus=len(units)):
                    src.write_bytes(b''.join(units))
                    opts = ('--dts-mix-drc', '37')
                    frames = self.inspect(src, units, rate, *opts)
                    self.assertTrue(all(f['exss_drc']['requested_percent'] == 37 for f in frames))
                    self.render(src, self.reference(units, drc=37), *opts)
        units = stereo_mix(self.low)
        src.write_bytes(b''.join(units))
        self.inspect(src, units, 48000, resampled=False)
        self.render(src, self.reference(units))

    def test_movie_clocks(self):
        src = self.root / 'movie.mp4'
        edits = ((41, 507), (904, 617))
        for rate in (48000, 96000):
            units = self.voices(rate)
            pcm = self.reference(units)
            factor = rate // 48000
            expected = b''.join(clip(pcm, a * factor, (a + n) * factor, 2) for a, n in edits)
            for fragmented in (False, True):
                with self.subTest(rate=rate, fragmented=fragmented):
                    data, offsets = mp4(units, edits, first_rate=144000 - rate, fragmented=fragmented)
                    src.write_bytes(data)
                    choices = self.invoke('tracks', src)[1]['dts_presentations']
                    self.assertEqual([p['sample_rate'] for p in choices], [rate, rate, 144000 - rate])
                    self.assertEqual(choices[0]['exss_mix_lookahead_samples'], 40 * factor)
                    frames = self.inspect(src, units, rate, offsets=offsets)
                    self.assertEqual([(f['packet'], f['packet_position'], f['packet_pts']) for f in frames],
                                     [(i, p, i * 512) for i, p in enumerate(offsets)])
                    self.render(src, expected)

    def test_delayed_group_diagnostic(self):
        # AU 0 is held. The invalid scale in AU 2 is evaluated only
        # after the next Core group, starting at AU 1, is assembled.
        src = self.root / 'broken.mp4'
        slow = alignment_parts(self.low[:2], 2, kind=19, mix=True)
        fast = xll_parts(self.high, kind=17, buffered=False)
        group = tuple(mix_au(pair, (None, Direct(scale)), rates=(48000, 96000))
                      for pair, scale in zip(zip(slow, fast[1:]), (61, 62)))
        data, offsets = mp4(self.voices(48000)[:1] + group, (), first_rate=96000, fragmented=True)
        src.write_bytes(data)
        error = self.invoke('inspect', src, *MIX, reject=True)
        diagnostic, = rows(error.splitlines()[0])
        self.assertEqual((diagnostic['au'], diagnostic['sample'], diagnostic['byte']), (1, 512, offsets[1]))

    def test_matroska_codec_delay(self):
        # Three samples at 96 kHz are exactly 31,250 ns. The same
        # programme can declare either asset's clock in the track header.
        src, schedule = self.root / 'delay.mkv', self.root / 'ranges.txt'
        schedule.write_text('1011 29\n0 47\n', encoding='ascii')
        # The two short delays round to zero at 48 kHz and one at 96 kHz.
        for rate, delays in ((96000, ((8000, 1), (10417, 1), (31250, 3), (52083, 5))),
                             (48000, ((10000, 0), (30000, 1)))):
            units = self.voices(rate)
            pcm = self.reference(units)
            for track in (48000, 96000):
                for ns, samples in delays:
                    entry = mkv_entry(2, track, codec_delay_ns=ns)
                    src.write_bytes(matroska_tracks([entry], [(1, 0, units, 0, 'ebml', 32)]))
                    trimmed = pcm[samples * 8:]
                    with self.subTest(track=track, rate=rate, ns=ns, mode='sequential'):
                        self.render(src, trimmed)
                    with self.subTest(track=track, rate=rate, ns=ns, mode='ranges'):
                        expected = clip(trimmed, 1011, 1040, 2) + clip(trimmed, 0, 47, 2)
                        report = self.render(src, expected, '--ranges', schedule)
                        self.assertEqual(report[0]['edited_samples'], len(trimmed) // 8)

    def test_laced_inheritance(self):
        src = self.root / 'lace.mkv'
        # Both layers omit static fields from AU 1 onward. A lace can
        # contain multiple AUs. Block padding reaches into an earlier lace.
        for rate in (48000, 96000):
            fast = xll_parts(self.high, kind=17, buffered=False)
            sources = (self.low, fast) if rate == 48000 else (fast, self.low)
            units = []
            for i, (a, b) in enumerate(zip(*sources)):
                first = mix_au((a,), (None,), masks=(1,), rates=(rate,))
                second = substream((b,), (Direct(61),), (1, 1), rates=(144000 - rate,))
                units.append(first + second if not i else omit_static(first) + omit_static(second))
            pcm = self.reference(units)
            for trim in (-14, 14):
                with self.subTest(rate=rate, trim=trim):
                    lace = (units[0] + units[1], units[2])
                    src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, lace, trim * 1000000, 'ebml', 32)]))
                    programme = self.invoke('tracks', src)[0]['dts_presentations'][0]
                    self.assertTrue(programme['codec_supported'], programme)
                    frames = self.inspect(src, units, rate)
                    self.assertEqual([(f['packet'], f['packet_offset']) for f in frames],
                                     [(0, 0), (0, len(units[0])), (1, 0)])
                    self.assertEqual([f['exss_asset_mask'] for f in frames], [0x101] * 3)
                    cut = abs(trim) * rate // 1000
                    self.render(src, pcm[cut * 8:] if trim < 0 else pcm[:-cut * 8])

    def test_split_core_and_preroll(self):
        # The 96 kHz MA asset waits one AU. Its 48 kHz Core cannot fill
        # that interval, so only preroll or an edit can omit it. The first
        # output begins inside a two-AU group. The following groups differ.
        cores = (self.low * 3)[:8]
        slow = tuple(part for begin, period in ((0, 2), (2, 4), (6, 2))
                     for part in alignment_parts(cores[begin:begin + period], period, kind=19, mix=True))
        fast = xll_parts(hd(self.root / 'ma-96000.dts', repeat=3).samples[:8])
        units = tuple(mix_au(pair, (None, Direct(61)), rates=(48000, 96000)) for pair in zip(slow, fast))
        pcm = self.reference(units, skip=1)
        src = self.root / 'group.dts'
        src.write_bytes(b''.join(units))
        self.invoke('inspect', src, *MIX, reject=True)
        self.inspect(src, units, 48000, START, skip=1, groups=(1, 4, 2))
        self.render(src, pcm, START)
        src = self.root / 'groups.mp4'
        for begin in (511, 543):
            edits = ((begin, 900), (2179, 1843))
            data, offsets = mp4(units, edits, fragmented=True)
            src.write_bytes(data)
            programme = self.invoke('tracks', src)[1]['dts_presentations'][0]
            self.assertTrue(programme['codec_supported'], programme)
            self.assertEqual(programme.get('dts_start_option'), START if begin < 512 else None)
            opts = (START,) if begin < 512 else ()
            self.inspect(src, units, 48000, *opts, skip=1, groups=(1, 4, 2), offsets=offsets)
            expected = b''.join(clip(pcm, max(0, a - 512), a + n - 512, 2) for a, n in edits)
            self.render(src, expected, *opts)

    def test_two_lossless_clocks(self):
        # Both XLL queues acquire their first frame at AU 1.
        low = xll_parts([(self.root / 'xll-stereo.dts').read_bytes()] * 3, kind=17)
        high = xll_parts(self.high, kind=17)
        units = tuple(mix_au(pair, (None, Direct(61)), rates=(96000, 48000)) for pair in zip(high, low))
        src = self.root / 'both.mkv'
        src.write_bytes(matroska_tracks([mkv_entry(2)], [(1, 0, units, 0, 'xiph', 32)]))
        programme = self.invoke('tracks', src)[0]['dts_presentations'][0]
        self.assertEqual(programme['probe'], 'first_lossless_access_unit')
        initial, *rest = self.inspect(src, units, 96000)
        self.assertTrue(initial['xll_muted'])
        self.assertFalse(any(frame['xll_muted'] for frame in rest))
        self.inspect(src, units, 96000, START, skip=1)
        pcm = self.reference(units)
        self.render(src, pcm)
        self.render(src, pcm[1024 * 8:], START)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('streams', type=Path)
    parser.add_argument('fixture', type=Path)
    parser.add_argument('--cli', type=Path, required=True)
    args, tests = parser.parse_known_args()
    unittest.main(argv=[__file__, *tests])

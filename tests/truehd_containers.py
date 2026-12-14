# SPDX-License-Identifier: Apache-2.0
"""Self-authored TrueHD in Matroska and MP4, checked on the audible sample clock."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, ebml, full, matroska_tracks, mkv_audio, mkv_block, words
from truehd_eight import pcm, surround
from truehd_fourth import evolution
from truehd_render import FRAME_BYTES_51, RAMP_64, RenderCase, points, timeline


def access_units(data):
    units = []
    while data:
        size = 2 * (int.from_bytes(data[:2], 'big') & 0xfff)
        assert 4 <= size <= len(data)
        units.append(data[:size])
        data = data[size:]
    return units


def mp4(*tracks, movie_clock=48000, elst=None):
    """One chunk per mlpa track. Starts in PCM frames, extents in movie ticks."""
    ftyp = box('ftyp', b'isom' + words(0) + b'isomiso6dby1')
    matrix = words(65536, 0, 0, 0, 65536, 0, 0, 0, 1 << 30)
    duration = max(extent for _, _, _, extent in tracks)
    movie = full('mvhd', words(0, 0, movie_clock, duration, 65536) + b'\x01\x00' + bytes(10)
                 + matrix + bytes(24) + words(len(tracks) + 1))
    handler = full('hdlr', words(0) + b'soun' + bytes(12) + b'audio\0')
    dref = full('dref', words(1) + box('url ', words(1)))
    payload = bytearray()
    for index, (samples, clock, start, extent) in enumerate(tracks, 1):
        ticks = [round(i * 40 * clock / 48000) for i in range(len(samples) + 1)]
        tkhd = box('tkhd', words(7, 0, 0, index, 0, extent) + bytes(12)
                   + b'\x01\x00\x00\x00' + matrix + bytes(8))
        edit = elst if start is None else full('elst', words(1, extent, start * clock // 48000, 65536))
        edits = box('edts', edit) if edit else b''
        mdhd = full('mdhd', words(0, 0, clock, ticks[-1], 0))
        # mlpa carries a 32-bit integer sample rate. dmlp copies format_info
        # and the 15-bit peak rate from the first major sync.
        head = samples[0]
        peak = int.from_bytes(head[18:20], 'big') & 0x7fff
        dmlp = box('dmlp', head[8:12] + struct.pack('>H', peak << 1) + bytes(4))
        entry = bytes(6) + b'\x00\x01' + bytes(8) + struct.pack('>HHII', 8, 16, 0, 48000)
        stsd = full('stsd', words(1) + box('mlpa', entry + dmlp))
        sync = [i for i, au in enumerate(samples, 1) if au[4:8] == bytes.fromhex('f8726fba')]
        stss = full('stss', words(len(sync), *sync))
        stts = full('stts', words(len(samples)) + b''.join(words(1, b-a) for a, b in zip(ticks, ticks[1:])))
        stsc = full('stsc', words(1, 1, len(samples), 1))
        stsz = full('stsz', words(0, len(samples), *map(len, samples)))
        stco = full('stco', words(1, len(ftyp) + 8 + len(payload)))
        stbl = box('stbl', stsd + stts + stss + stsc + stsz + stco)
        minf = box('minf', full('smhd', words(0)) + box('dinf', dref) + stbl)
        movie += box('trak', tkhd + edits + box('mdia', mdhd + handler + minf))
        payload.extend(b''.join(samples))
    return ftyp + box('mdat', payload) + box('moov', movie)


def matroska(*blocks, delay=None):
    track = mkv_audio(b'A_TRUEHD', channels=8, codec_delay_ns=delay)
    return matroska_tracks([track], ((1, *block) for block in blocks))


class ContainerTests(RenderCase):
    def setUp(self):
        self.raw = timeline(last_extra=evolution(points('L', timing=RAMP_64), 16))
        self.aus = access_units(self.raw)
        # The final AU carries seven samples of end padding. Reference the
        # authored slot values directly and compare the speaker mix bitwise
        # to the elementary stream whose ramps are tested in truehd_render.
        signals = pcm([(64 << 14, -96 << 14, (32 + i // 40) << 14) for i in range(353)])
        self.references = [
            ((self.exe, '--target', '5.1'), self.render(self.raw), FRAME_BYTES_51),
            ((self.decoder, '--presentation', '3'), signals, 9),
        ]

    def check_tool(self, data, command, expected):
        with tempfile.TemporaryDirectory() as tmp:
            source, output = Path(tmp) / 'input', Path(tmp) / 'output'
            source.write_bytes(data)
            result = subprocess.run([*command, source, output], capture_output=True, text=True)
            if expected is None:
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertFalse(output.exists())
            else:
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(output.read_bytes(), expected)

    def check(self, data, spans, *options):
        """Spans are half-open ranges on the original timeline. None means rejection."""
        for command, raw, stride in self.references:
            with self.subTest(tool=command[0], options=options, spans=spans):
                expected = None if spans is None else b''.join(raw[a*stride:b*stride] for a, b in spans)
                self.check_tool(data, [*command, *options], expected)

    def test_probe_stream_coordinates(self):
        both = mp4((self.aus, 48000, 0, 353), (self.aus, 90000, 72, 264))
        mkv = matroska((0, self.aus[:6], -2_000_000, 'ebml', 5), (5, b''.join(self.aus[6:]), 0))
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'input'
            for data, index in ((both, 1), (mkv, 0)):
                source.write_bytes(data)
                lines = subprocess.check_output([self.probe, '--stream', str(index), '--units',
                                                 '--embedded-oamd', source])
                rows = [json.loads(line) for line in lines.splitlines()]
                summary = rows[-1]
                self.assertEqual((summary['stream'], summary['byte_coordinates']), (index, 'elementary'))
                self.assertEqual((summary['access_units'], summary['bytes'], summary['nominal_samples']),
                                 (9, len(self.raw), 360))
                self.assertEqual([r['begin_sample'] for r in rows if r['type'] == 'embedded_oamd_update'],
                                 [65520 + i for i in (55, 87, 336)])

    def test_matroska_packets(self):
        # Sub-millisecond AUs can have identical packet timestamps.
        units = self.aus
        self.check(matroska(*[(round(i * 40 / 48), au, 0) for i, au in enumerate(units)]), [(0, 353)])
        self.check(matroska((0, b''.join(units[:6]), 0), (5, b''.join(units[6:]), 0)), [(0, 353)])

    def test_matroska_clock_jump(self):
        # A millisecond clock can map two AUs to one timestamp. A genuine
        # gap or reversal in a later Block cannot be concatenated silently.
        for jump in (1000, -5):
            stamps = [round(i * 40 / 48) + (jump if i >= 6 else 0) for i in range(len(self.aus))]
            stream = matroska(*[(t, au, 0) for t, au in zip(stamps, self.aus)])
            self.check(stream, None, '--frames', '1')

    def test_matroska_selection(self):
        video = ebml('83', b'\x01') + ebml('86', b'V_VP8') + ebml('e0', ebml('b0', b'\x10') + ebml('ba', b'\x10'))
        audio = mkv_audio(b'A_TRUEHD', channels=8)
        self.check(matroska_tracks([mkv_audio(b'A_PCM/INT/LIT')], [(1, 0, bytes(720), 0)]), None)
        single = matroska_tracks([video, audio], [(2, 0, self.raw, 0)])
        self.check(single, [(0, 353)])
        both = matroska_tracks([video, audio, audio], [(2, 0, surround(), 0), (3, 0, self.raw, -2_000_000)])
        self.check(both, None)
        self.check(both, None, '--stream', '0')
        self.check(both, None, '--stream', '3')
        self.check(both, [(96, 353)], '--stream', '2')
        self.check_tool(both, [self.decoder, '--stream', '1'], pcm([(10, 20, 30, 40, 70, 80, 50, 60)] * 40))

    def test_unselected_track_lacing_error(self):
        # Change a fixed lace count from two to three after a valid prefix.
        # Its payload then cannot divide evenly. Track 2 remains intact.
        audio = mkv_audio(b'A_TRUEHD', channels=8)
        pair = self.aus[3:5]
        blocks = [(1, 0, b''.join(self.aus[:3]), 0), (1, 3, pair, 0, 'fixed', 2), (2, 3, self.raw, 0)]
        data = bytearray(matroska_tracks([audio, audio], blocks))
        data[data.index(mkv_block(1, 3, pair, 'fixed')) + 4] = 2
        self.check(data, None, '--stream', '0')
        self.check(data, [(0, 353)], '--stream', '1')

    def test_matroska_laces(self):
        # 2 ms spans two full AUs and part of a third. Each BlockGroup
        # carries one cut, regardless of how many packets it produces.
        units = self.aus
        for mode in ('xiph', 'ebml'):
            with self.subTest(lacing=mode):
                for pad, spans in ((2, [(0, 144), (240, 353)]), (-2, [(96, 353)])):
                    data = matroska((0, units[:6], pad * 1_000_000, mode, 5), (5, b''.join(units[6:]), 0))
                    self.check(data, spans)
        for pad, spans in ((2, [(0, 224), (320, 353)]), (-2, [(0, 120), (216, 353)])):
            data = matroska((0, b''.join(units[:3]), 0), (3, units[3:8], pad * 1_000_000, 'fixed', 4),
                            (7, units[8], 0))
            self.check(data, spans)

    def test_matroska_delay_and_adjacent_cuts(self):
        # CodecDelay and negative DiscardPadding overlap at the head.
        units = self.aus
        data = matroska((0, units[:6], -1_000_000, 'ebml', 5), (5, b''.join(units[6:]), 0), delay=2_000_000)
        self.check(data, [(96, 353)])
        # The range crosses a hole between two blocks, while both ramps
        # continue advancing on the original audio clock.
        data = matroska((0, units[:3], 1_000_000, 'xiph', 3), (3, units[3:8], -2_000_000, 'fixed', 4),
                        (7, units[8], 0))
        self.check(data, [(0, 72), (216, 353)])
        self.check(data, [(63, 72), (216, 247)], '--start-sample', '63', '--frames', '40')

    def test_mp4_edit_and_range(self):
        # A 90 kHz edit starts at tick 135 in AU 1 and ends 16 frames
        # into the last AU. AU 0 still supplies the first active ramp.
        edit = (self.aus, 90000, 72, 264)
        data = mp4(edit)
        self.check(data, [(72, 336)])
        self.check(data, [(85, 115)], '--start-sample', '13', '--frames', '30')
        self.check(data, [(320, 336)], '--start-sample', '248')
        self.check(data, None, '--start-sample', '248', '--frames', '17')
        raw = (self.aus, 48000, None, 360)
        both = mp4(raw, edit)
        self.check(both, None)
        self.check(both, [(0, 353)], '--stream', '0')
        self.check(both, [(72, 336)], '--stream', '1')
        # A duplicate track_ID makes the selected stream's edit ambiguous.
        duplicate = bytearray(both)
        struct.pack_into('>I', duplicate, duplicate.rindex(b'tkhd') + 16, 1)
        self.check(duplicate, None, '--stream', '1')
        # At 10 kHz, six 8- or 9-tick packets span exactly 240 frames.
        # This prefix has no codec padding to hide a rounded-off tail.
        self.check(mp4((self.aus[:6], 10000, None, 240)), [(0, 240)])

    def test_mp4_short_edits(self):
        # FFmpeg 9.0.2 reports identical packet timestamps and padding for
        # these final-AU edits. A new ramp at 336 distinguishes their PCM.
        for start, extent, end in ((120, 80, 200), (328, 8, 336), (344, 8, 352), (352, 8, 353)):
            data = mp4((self.aus, 90000, start, extent))
            self.check(data, [(start, end)])
        wide = box('elst', words(1 << 24, 1) + struct.pack('>QqI', 8, 645, 65536))
        self.check(mp4((self.aus, 90000, None, 8), elst=wide), [(344, 352)])
        # [631, 633) ticks at 90 kHz maps to [336 + 8/15, 337 + 9/15).
        # Only frame 337 lies in this interval.
        fractional = full('elst', words(1, 2, 631, 65536))
        self.check(mp4((self.aus, 90000, None, 2), movie_clock=90000, elst=fractional), [(337, 338)])

    def test_mp4_unsupported_edits(self):
        multiple = full('elst', words(2, 40, 0, 65536, 40, 300, 65536))
        double_speed = full('elst', words(1, 80, 0, 2 << 16))
        for edit in (multiple, double_speed):
            self.check(mp4((self.aus, 90000, None, 80), elst=edit), None)

    @unittest.skipUnless('--binaural' in sys.argv, 'needs the scene binaural backend')
    def test_binaural_delay_and_drain(self):
        # After delay compensation only the first 98 frames precede the
        # filter drain. Edits take effect on this same continuous mix.
        ears = self.render(self.raw, 'binaural')
        self.assertEqual(len(ears), 353 * 8)
        command = [self.exe, '--target', 'binaural']
        edit = mp4((self.aus, 90000, 72, 264))
        self.check_tool(edit, [*command, '--start-sample', '13', '--frames', '30'], ears[85*8:115*8])
        self.check_tool(mp4((self.aus, 90000, 344, 8)), command, ears[344*8:352*8])
        gap = matroska((0, self.aus[:6], 2_000_000, 'ebml', 5), (5, b''.join(self.aus[6:]), 0))
        self.check_tool(gap, command, ears[:144*8] + ears[240*8:])

    def test_invalid_tail_does_not_publish_a_prefix(self):
        units = self.aus
        broken = units[:-1] + [units[-1][:-2]]
        # The edit itself hides the damaged final AU.
        self.check(mp4((broken, 48000, 0, 80)), None, '--frames', '1')
        self.check(matroska((0, b''.join(units[:-1]), 0), (7, broken[-1], 0)), None, '--frames', '1')
        # A short read of the final SimpleBlock can also look like clean
        # demuxer EOF after the first eight complete AUs.
        complete = matroska((0, b''.join(units[:-1]), 0), (7, units[-1], 0))
        self.check(complete[:-1], None, '--frames', '1')
        for sign in (-1, 1):
            # The middle block is only 200 samples. There are enough
            # samples in the entire track to hide a misplaced 240-frame cut.
            data = matroska((0, b''.join(units[:3]), 0), (3, units[3:8], sign * 5_000_000, 'fixed', 4),
                            (7, units[8], 0))
            self.check(data, None, '--frames', '1')


if __name__ == '__main__':
    ContainerTests.exe = sys.argv.pop(1)
    ContainerTests.decoder = sys.argv.pop(1)
    ContainerTests.probe = sys.argv.pop(1)
    if '--binaural' in sys.argv:
        sys.argv.remove('--binaural')
    unittest.main()

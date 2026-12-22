# SPDX-License-Identifier: Apache-2.0
"""AC-4 HFR transmission samples and codec-frame PCM in ISO BMFF."""
from struct import pack
import sys
import unittest

from ac4_ajoc_cli import AjocFile, program
from ac4_direct_qmf import direct
from ac4_movie_cli import CODED, MOVIE
from ac4_mp4 import bits, dsi_v1, movie
from ac4_objects_cli import frame
from ac4_rate_cli import TICKS
from coded_mp4_fixture import box, full, words
from fixtures.ac4_adaptive import packet, program as adaptive_program
from fixtures.ac4_hfr import RATES, fragment
from fixtures.ac4_wet import wet_program


def config(index, fraction, *, objects=0, downmix=0, multiplier=1):
    # Part 2 Tables E.12–14. Direct objects, static 5.0 A-JOC or adaptive
    # A-JOC. The two object counts exclude the separate LFE signal.
    fields = [(31, 5), (1, 3), (0, 1), (multiplier // 2, 2), (fraction // 2, 2), (0, 16)]
    if downmix:
        core, group = [(2, 2)], [(2, 2), (downmix-1, 4)]
    elif objects:
        core, group = [(3, 2), (0, 2)], [(3, 2)]
    else:
        core, group = [(0, 1)], [(0, 1)]
    if objects:
        group += [(objects-1, 6)]
    body = bits(fields + core + [(0, 1), (4, 3), (1, 8), (0, 3)] + group + [(4, 4), (0, 5)])
    return dsi_v1(index, presentations=[bytes([1, len(body)]) + body])


def split(units, index, fraction):
    return [part for i, unit in enumerate(units) for part in fragment(unit, index, fraction, i*fraction)]


def track(parts, index, fraction, *, start=None, edits=(), movie_scale=48000, dsi=None):
    # One sample per raw_ac4_frame, including all continuation frames.
    ticks = TICKS[index]
    scale, delta = (240000, ticks) if ticks % 5 else (48000, ticks // 5)
    data, _ = movie([p[4:] for p in parts], [delta]*len(parts), scale=scale, movie_scale=movie_scale,
                    dsi=dsi or config(index, fraction), sync=[bool(p[6] & 0x20) for p in parts],
                    start=start, edits=edits, edit_version=int(start is not None))
    return data


class HighRateMovie(AjocFile):
    kind = 'ac4-objects'

    def test_transmission_clocks(self):
        for (index, fraction), audio in RATES.items():
            with self.subTest(index=index, fraction=fraction):
                units = [direct(2, i, audio) for i in range(3)]
                _, expected = self.run_file(b''.join(units))
                parts = split(units, index, fraction)
                # Replaying the whole track exercises the PCM extent
                # calculation even when the last interval is fractional.
                duration = 3*TICKS[audio]
                data = track(parts, index, fraction, edits=[(duration, 0)]*2, movie_scale=240000)
                report, pcm = self.run_file(data, *MOVIE)
                self.assertEqual((report['frame_rate_index'], report['audio_frame_rate_index'],
                                  report['rate_fraction']), (index, audio, fraction))
                self.assertEqual((report['transmission_frames'], report['decoded_access_units'],
                                  report['access_units']), (3*fraction, 3, 3))
                count = 2*(duration//5)
                self.assertEqual((report['frames'], len(pcm)), (count, 8*count))
                self.assertEqual(pcm, expected*2)

    def test_preroll_replay_and_gaps(self):
        for kind, fraction, objects, downmix in (
            ('ac4-objects', 4, 0, 0), ('ac4-objects-qmf', 2, 0, 0),
            ('ac4-ajoc-core', 2, 6, 0), ('ac4-ajoc-objects', 4, 6, 0), ('ac4-ajoc-wet', 2, 3, 0),
            ('ac4-ajoc-adaptive', 4, 6, 5), ('ac4-ajoc-adaptive-core', 2, 4, 3),
            ('ac4-ajoc-adaptive-core-qin', 4, 6, 5),
        ):
            with self.subTest(kind=kind):
                audio = RATES[11, fraction]
                if downmix:
                    units = adaptive_program(downmix, True, wet=True, triple=True, index=audio)
                elif kind == 'ac4-ajoc-wet':
                    units = wet_program(index=audio)
                elif objects:
                    units = program(3, index=audio)
                else:
                    units = [direct(2, i, audio) for i in range(5)]
                ref, pcm = self.run_file(b''.join(units), kind=kind)
                stride = 4*ref['channels']
                parts = split(units, 11, fraction)
                raw, samples = self.run_file(b''.join(parts), kind=kind)
                self.assertEqual(samples, pcm)
                self.assertEqual(raw, dict(ref, frame_rate_index=11, audio_frame_rate_index=audio,
                                           rate_fraction=fraction, transmission_frames=len(parts)))
                origin = 2**55 + 7
                first = (len(units)-1)*TICKS[audio]//5 - 11
                cut = (43, origin + 5*first - 1)
                edits = [(3, -1), cut, (5, -1), (13, origin), cut, (8, -1)]
                data = track(parts, 11, fraction, start=origin, edits=edits, movie_scale=90000,
                             dsi=config(11, fraction, objects=objects, downmix=downmix))
                # The preroll is measured in complete codec frames even
                # with four transport samples and delayed QMF/FIR output.
                report, trimmed = self.run_file(data, *CODED, '--preroll', '2', kind=kind)
                self.assertEqual(trimmed, pcm[(2*TICKS[audio]//5)*stride:])
                self.assertEqual((report['preroll'], report['access_units'], report['transmission_frames']),
                                 (2, len(units)-2, len(parts)))
                # Cumulative 90 kHz edit endpoints round up to samples
                # 2, 25, 28, 35, 58 and 62. Both cuts cross the last AU boundary.
                report, output = self.run_file(data, *MOVIE, kind=kind)
                excerpt = pcm[first*stride:(first+23)*stride]
                self.assertEqual(output, bytes(2*stride) + excerpt + bytes(3*stride) +
                                 pcm[:7*stride] + excerpt + bytes(4*stride))
                self.assertEqual((report['decoded_access_units'], report['access_units'],
                                  report['frames'], report['empty_edit_frames']), (len(units), 3, 62, 9))

    def test_open_edit_in_second_movie_fragment(self):
        # E.3 requires a sync sample at the start of each movie fragment.
        # The edit itself may start on the last continuation sample.
        units = [frame(2, i, index=3) for i in range(3)]
        _, pcm = self.run_file(b''.join(units))
        parts = split(units, 11, 4)
        origin = 2**42 + 13
        elapsed = (len(parts)-1)*2002
        start = origin + 8*2002
        prefix = track(parts[:8], 11, 4, start=origin, edits=[(0, origin+elapsed)])
        last = [p[4:] for p in parts[8:]]

        def complete(tfdt):
            header = full(b'tfhd', words(7, 2002, 0x10000), 0x20028)
            if tfdt is not None:
                header += full(b'tfdt', pack('>Q', tfdt), 1 << 24)

            def moof(offset):
                run = full(b'trun', words(4, offset, 0, *map(len, last)), 0x205)
                return box(b'moof', full(b'mfhd', words(2)) + box(b'traf', header + run))

            return prefix + moof(len(moof(0))+8) + box(b'mdat', b''.join(last))

        first = (elapsed+4)//5
        for tfdt in (None, start):
            report, output = self.run_file(complete(tfdt), *MOVIE)
            self.assertEqual(output, pcm[first*8:])
            self.assertEqual((report['frames'], report['access_units']), (4804-first, 1))
        for tfdt in (start-1, start+1):
            self.run_file(complete(tfdt), *MOVIE, reject=True)
        self.run_file(track(parts[:-1], 11, 4, start=origin), *CODED, reject=True)

    def test_splice_phase_inside_group(self):
        # Table 47. Counters 0,7 yield phases 0,2.
        # The second piece matches the tail of a fresh 6,7 group.
        unit = frame(1, 0, index=8)
        head = self.run_file(unit)[1]
        tail = self.run_file(frame(1, 3, index=8))[1]
        parts = fragment(unit, 11, 2, 0, next_seq=7)
        data = track(parts, 11, 2, edits=[(4004, 0)], movie_scale=240000)
        report, pcm = self.run_file(data, *MOVIE)
        self.assertEqual(report['frames'], 801)
        self.assertEqual(pcm, head[:400*4] + tail[400*4:])

        # The last 0,1 has phases 1,1. The five groups deliver
        # 801+800+801+801+800 samples, exactly one below nominal.
        parts = [p for s in (8, 0, 2, 4, 0) for p in fragment(unit, 11, 2, s)]
        data = track(parts, 11, 2, edits=[(4004, 0)]*2)
        coded = self.run_file(data, *CODED)[1]
        report, replay = self.run_file(data, *MOVIE)
        self.assertEqual(report['frames'], 8006)
        self.assertEqual(replay, coded*2)

        # Two 800-sample pieces drift by 8 media ticks, outside the
        # single-sample movie tolerance. Coded export keeps both pieces.
        parts = fragment(frame(1, 0, index=3), 8, 2, 0, next_seq=5)
        data = track(parts, 8, 2)
        self.assertEqual(self.run_file(data, *CODED)[0]['frames'], 1600)
        self.run_file(data, *MOVIE, reject=True)

    def test_adaptive_splice_edits(self):
        # Three coded frames. Table 47 uses five ticks per output sample.
        # The first two cases cross the tolerance in opposite directions
        # at the splice but finish within one sample of the movie clock.
        kind = 'ac4-ajoc-adaptive'
        for index, fraction, prior, resume, sizes, reject in (
            (8, 2, 0, 5, (1601, 1601, 1602), True),    # -6 ticks, ends at -4
            (11, 2, 2, 9, (801, 802, 800), True),      # +7 ticks, ends at +3
            (8, 2, 2, 3, (1602, 1602, 1601), False),   # +5 is permitted
            (11, 2, 4, 5, (801, 800, 801), False),     # -5 is permitted
            (11, 4, 0, 17, (1601, 1603, 1601), False),
        ):
            unit = packet(5, True, 0, index=RATES[index, fraction], triple=True, wet=True)
            parts = (fragment(unit, index, fraction, prior)
                     + fragment(unit, index, fraction, 0, next_seq=resume)
                     + fragment(unit, index, fraction, resume + fraction - 1))
            report, pcm = self.run_file(b''.join(parts), kind=kind)
            stride = 4 * report['channels']
            self.assertEqual(len(pcm), sum(sizes) * stride)
            cut = sum(sizes[:2]) - 9
            for origin in (None, 2**50 + 77):
                with self.subTest(index=index, fraction=fraction, resume=resume, origin=origin):
                    data = track(parts, index, fraction, start=origin, dsi=config(index, fraction, objects=6, downmix=5),
                                 edits=[(17, (origin or 0) + 5 * cut)] * 2)
                    self.assertEqual(self.run_file(data, *CODED, kind=kind)[1], pcm)
                    result = self.run_file(data, *MOVIE, kind=kind, reject=reject)
                    if not reject:
                        excerpt = pcm[cut*stride:(cut+17)*stride]
                        self.assertTrue(any(excerpt))
                        self.assertEqual(result[1], excerpt * 2)

    def test_dsi_matches_coding_and_object_widths(self):
        parts = split(adaptive_program(5, True, index=3, triple=True), 11, 4)
        for objects, downmix in ((0, 0), (6, 0), (5, 5), (6, 4)):
            with self.subTest(objects=objects, downmix=downmix):
                dsi = config(11, 4, objects=objects, downmix=downmix)
                self.run_file(track(parts, 11, 4, dsi=dsi), *CODED, kind='ac4-ajoc-adaptive', reject=True)

    def test_dsi_toc_and_sample_timing(self):
        for index, fraction, divisor, multiplier in ((8, 2, 1, 1), (8, 2, 1, 2), (11, 4, 2, 1)):
            with self.subTest(index=index, divisor=divisor, multiplier=multiplier):
                parts = fragment(frame(1, 0, index=3), index, fraction, 0)
                wrong = config(index, divisor, multiplier=multiplier)
                self.run_file(track(parts, index, fraction, dsi=wrong), *MOVIE, reject=True)
        # A valid /4 TOC cannot use the sample clock of its audio frames.
        parts = fragment(frame(1, 0, index=3), 11, 4, 0)
        self.run_file(track(parts, 3, 1), *CODED, reject=True)
        for scale, delta, sync in ((48000, 400, False), (240000, 8008, False), (240000, 2002, True)):
            data, _ = movie([p[4:] for p in parts], [delta]*4, scale=scale, dsi=config(11, 4),
                            start=0, sync=[True, sync, False, False], edits=[])
            self.run_file(data, *MOVIE, reject=True)


if __name__ == '__main__':
    HighRateMovie.tool = sys.argv.pop(1)
    unittest.main()

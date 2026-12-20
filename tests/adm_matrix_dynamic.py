# SPDX-License-Identifier: Apache-2.0
"""Check a time-varying Matrix encoder and decoder on their own sample clocks."""
import argparse
from array import array
from fractions import Fraction
from itertools import product
import sys
import unittest

from fixtures import adm_matrix as mx, adm_matrix_chain as chain, adm_matrix_dynamic as dyn
from fixtures.adm_matrix_dynamic import block, snapshot


def serial_pcm():
    samples = mx.SAMPLES * 2
    n = len(mx.SAMPLES)
    stereo = []
    for i, (a, b) in enumerate(chain.encode(samples)):
        if i >= n:
            # The first C input to the new ramp belongs to the preceding frame.
            t = (i - n) / n
            a = (.5 + t) * (samples[i][0] - samples[i][4] / 2 + (.5 - t) * samples[i - 1][2])
        stereo.append((.75 * (a + b / 2), .5 * (b - a / 2)))
    return stereo


class DynamicMatrixTests(unittest.TestCase):
    def check_pcm(self, frame, bindings, expected, start):
        self.assertEqual((frame.start_sample, frame.sample_rate), (start, 48000))
        self.assertGreater(frame.sample_count, 0)
        self.assertEqual(tuple(b.channel_id for b in bindings), mx.INPUTS[:2])
        self.assertCountEqual(frame.signal_ids, [b.signal_id for b in bindings])
        rows = expected[start:start + frame.sample_count]
        for side, binding in enumerate(bindings):
            self.assertEqual(frame.plane(binding.signal_id), array("f", (row[side] for row in rows)),
                             f"side {side}, samples [{start}, {start + len(rows)})")

    def check_reads(self, reader, samples, seeks):
        self.assertEqual(reader.metadata.readable_frames, len(samples))
        for epoch, (offset, size) in enumerate(((0, 256), *seeks)):
            if epoch:
                reader.seek(offset)
            while (frame := reader.read(size)) is not None:
                self.assertEqual(frame.epoch, epoch)
                self.assertLessEqual(frame.sample_count, size)
                self.check_pcm(frame, reader.current_metadata.bindings, samples, offset)
                offset += frame.sample_count
            self.assertEqual(offset, len(samples))

    def test_three_input_forms(self):
        for form in chain.FORMS:
            with self.subTest(form=form), library.adm_reader(dyn.wave(form)) as reader:
                lo, ro = reader.metadata.bindings
                if form == "raw":
                    self.assertEqual(tuple(b.channel_id for b in lo.matrix_buses), chain.BUSES[::-1])
                    self.assertEqual(tuple(b.channel_id for b in ro.matrix_buses), chain.BUSES)
                    self.assertEqual([(t.bus_index, t.delay_samples) for t in lo.matrix_terms],
                                     [(0, 3), (1, 1), (1, 3), (0, 1), (1, 6), (0, 0)])
                    self.assertEqual([(t.bus_index, t.delay_samples) for t in ro.matrix_terms],
                                     [(0, 6), (1, 0), (0, 0)])
                    for binding in (lo, ro):
                        for term in binding.matrix_terms:
                            self.assertEqual(term.channel_id, binding.matrix_buses[term.bus_index].channel_id)
                            self.assertEqual((term.track_uid, term.physical_track, term.encoding), (None, None, None))
                elif form == "encoded":
                    for binding in (lo, ro):
                        self.assertEqual(binding.matrix_buses, ())
                        for term in binding.matrix_terms:
                            side = chain.BUSES.index(term.channel_id)
                            self.assertEqual((term.bus_index, term.track_uid, term.physical_track),
                                             (None, mx.UIDS[side], 2 - side))
                else:
                    for side, binding in enumerate((lo, ro)):
                        self.assertEqual((binding.track_uid, binding.physical_track), (mx.UIDS[side], 2 - side))
                        self.assertEqual((binding.matrix_terms, binding.matrix_buses, binding.matrix_blocks),
                                         ((), (), ()))
                self.check_reads(reader, dyn.STEREO, ((23, 3), (12, 5), (0, 1)))

    def test_independent_timing_and_input_identity(self):
        with library.adm_reader(dyn.wave()) as reader:
            lo, ro = reader.metadata.bindings
        b, a = lo.matrix_buses
        self.assertEqual(ro.matrix_buses, (a, b))
        self.assertEqual([(r.first_term, r.term_count) for r in a.matrix_blocks], [(0, 3), (3, 3), (6, 2), (8, 2)])
        self.assertEqual([(r.first_term, r.term_count) for r in lo.matrix_blocks], [(0, 2), (2, 2), (4, 2)])
        for row, start, end, finish, first, last in (
                (a, 8.5, 16.5, 16.5, .5, 1.5), (b, 10.25, 19.75, 14.25, 1.5, .5),
                (lo, 9.5, 17.5, 17.5, .75, 1.25)):
            ramp = row.matrix_blocks[1]
            self.assertEqual((ramp.begin_sample - ramp.begin_fraction, ramp.end_sample - ramp.end_fraction,
                              ramp.interpolation_end_sample - ramp.interpolation_end_fraction),
                             (Fraction(start), Fraction(end), Fraction(finish)))
            self.assertEqual((ramp.start_gain, ramp.gain), (first, last))
        # C moves from second to third in A. Its gain follows the source, its delay changes at once.
        for term, delay, first, last in ((a.matrix_terms[1], 1, .5, .5), (a.matrix_terms[5], 6, .5, -.5),
                                        (b.matrix_terms[6], 2, -.25, .75)):
            self.assertEqual((term.channel_id, term.track_uid, term.physical_track, term.chna_row),
                             (mx.INPUTS[2], mx.UIDS[2], mx.TRACKS.index(2) + 1, mx.ROWS.index(2)))
            self.assertEqual((term.bus_index, term.delay_samples, term.start_coefficient_gain, term.coefficient_gain),
                             (None, delay, first, last))

    def test_decoder_tail_of_one_timed_bus(self):
        scene = chain.document()
        block(scene, chain.BUSES[0]).attrib.update(rtime="00:00:00.00000S48000", duration="00:00:00.00133S48000")
        block(scene, mx.MATRIX[1]).find("matrix/coefficient").set("delay", "2.70833")
        samples = mx.SAMPLES * 9
        buses = [(a if i < 133 else 0, b) for i, (a, b) in enumerate(chain.encode(samples))]
        # Ro still receives A through sample 262. B is untimed throughout.
        stereo = [(lo, buses[n][1] / 2 - (buses[n - 130][0] / 4 if n >= 130 else 0))
                  for n, (lo, _) in enumerate(chain.decode(buses))]
        with library.adm_reader(mx._bw64(scene, 24, mx.TRACKS, mx.ROWS, samples)) as reader:
            self.assertEqual(reader.metadata.bindings[0].matrix_buses[0].matrix_blocks, ())
            self.check_reads(reader, stereo, ((262, 2), (128, 3), (129, 137)))

    def test_silent_input_skips_physical_history(self):
        scene = dyn.document()
        # C travels through both buses. Its long delay exceeds the physical history budget.
        for term in scene.findall(f".//coefficient[.='{mx.INPUTS[2]}']"):
            term.set("delay", "100000")
        with self.assertRaises(ooa.Error) as error:
            library.adm_reader(chain.wave(scene=scene))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                         ("limit_exceeded", "reader"))
        scene.find(f"audioObject/audioTrackUIDRef[.='{mx.UIDS[2]}']").text = "ATU_00000000"
        silent = tuple(row[:2] + (0,) + row[3:] for row in mx.SAMPLES)
        with library.adm_reader(chain.wave(scene=scene)) as reader:
            for bus in reader.metadata.bindings[0].matrix_buses:
                for term in bus.matrix_terms:
                    if term.channel_id == mx.INPUTS[2]:
                        self.assertEqual((term.track_uid, term.physical_track, term.chna_row), (None, None, None))
            self.check_reads(reader, dyn.decode(dyn.encode(silent)), ((11, 3),))

    def test_ambiguous_encoder_ramp(self):
        scene = dyn.document()
        row = scene.find(f"audioChannelFormat[@audioChannelFormatID='{chain.BUSES[0]}']")
        # A second L replaces C in the ramp. No unique pairing with the previous block exists.
        row[1].find(f"matrix/coefficient[.='{mx.INPUTS[2]}']").text = mx.INPUTS[0]
        with self.assertRaises(ooa.Error) as error:
            library.adm_reader(chain.wave(scene=scene))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                         ("unsupported", "binding"))

    def test_sxml_predecessor_and_seek(self):
        n = len(mx.SAMPLES)
        with library.adm_multi_reader(mx.split_scenes(snapshot(0), snapshot(1))) as reader:
            for bus in reader.metadata.bindings[0].matrix_buses:
                for term in bus.matrix_terms:
                    k = mx.INPUTS.index(term.channel_id)
                    transport, tracks = next((key, t) for key, t in mx.TRANSPORTS.items() if k in t)
                    self.assertEqual((term.transport_id, term.transport_track, term.track_uid),
                                     (transport, tracks.index(k) + 1, mx.UIDS[k]))
            self.check_reads(reader, serial_pcm(), ((n + 9, 7), (n - 1, 3), (n, 4)))

    def test_live_predecessor_and_track_move(self):
        expected = serial_pcm()
        n = len(mx.SAMPLES)
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for index, tracks in enumerate((mx.TRACKS, mx.TRACKS[::-1])):
                reader.push(mx.serial({"TP_0001": tracks}, index, scene=snapshot(index)))
                bindings = reader.metadata.bindings
                a = bindings[1].matrix_buses[0]
                ramp = a.matrix_blocks[-1]
                self.assertEqual((ramp.begin_sample, ramp.start_gain, ramp.gain), (index * n, .5, .5 + index))
                for term in a.matrix_terms:
                    k = mx.INPUTS.index(term.channel_id)
                    self.assertEqual((term.track_uid, term.physical_track, term.chna_row),
                                     (mx.UIDS[k], tracks.index(k) + 1, tracks.index(k)))
                for start, end in ((0, 1), (1, 7), (7, n)):
                    pcm = array("f", (row[k] for row in mx.SAMPLES[start:end] for k in tracks))
                    self.check_pcm(reader.read(pcm), bindings, expected, index * n + start)
                self.assertEqual(reader.remaining, 0)

    def test_live_delay_first_used_after_gap(self):
        # L enters the history plan only in frame 2. Its first tap needs six samples.
        n = len(mx.SAMPLES)
        mapping = {"TP_0001": mx.TRACKS}
        pcm = array("f", (row[k] for row in mx.SAMPLES for k in mx.TRACKS))
        shifted = tuple(((mx.SAMPLES[i - 6][0] if i >= 6 else 0),) + row[1:] for i, row in enumerate(mx.SAMPLES))
        buses = chain.encode(mx.SAMPLES + shifted)[n:]
        for stage, offset in product(("encode", "decode"), (5, 6)):
            scene = snapshot(1, ramp=False)
            a = block(scene, chain.BUSES[0])
            a.find(f"matrix/coefficient[.='{mx.INPUTS[0]}']").set("delay", "0.125")
            rows = (a,) if stage == "encode" else (block(scene, c) for c in mx.MATRIX)
            for row in rows:
                row.attrib.update(rtime=f"00:00:00.{n + offset:05}S48000", duration=f"00:00:00.{n - offset:05}S48000")
            with self.subTest(stage=stage, offset=offset), \
                    library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
                reader.push(mx.serial(mapping, scene=snapshot(0)))
                reader.read(pcm)
                packet = mx.serial(mapping, 1, scene=scene)
                if offset < 6:
                    with self.assertRaises(ooa.Error) as error:
                        reader.push(packet)
                    self.assertEqual(error.exception.status_name, "unsupported")
                    continue
                reader.push(packet)
                expected = serial_pcm()[:n]
                for i, (value, b) in enumerate(buses):
                    if i < offset:
                        value = 0
                        if stage == "decode":
                            b = 0
                    expected.append((.75 * (value + b / 2), .5 * (b - value / 2)))
                self.check_pcm(reader.read(pcm), reader.metadata.bindings, expected, n)
                self.assertEqual(reader.remaining, 0)

    def test_new_delay_at_the_zero_endpoint_of_an_encoder_ramp(self):
        # The first tap has weight zero at n. At n+1 it needs either
        # the current frame's impulse (one sample) or missing history (two).
        n = len(mx.SAMPLES)
        mapping = {"TP_0001": mx.TRACKS}
        silence = array("f", [0]) * (6 * n)
        impulse = silence[:]
        impulse[mx.TRACKS.index(0)] = 1
        left = f"matrix/coefficient[.='{mx.INPUTS[0]}']"
        first = snapshot(0)
        block(first, chain.BUSES[0]).find(left).set("gain", "0")
        for delay, milliseconds in ((1, "0.02"), (2, "0.04")):
            second = snapshot(1, ramp=False)
            block(second, chain.BUSES[0]).find(left).set("delay", milliseconds)
            with self.subTest(delay=delay), library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
                reader.push(mx.serial(mapping, scene=first))
                reader.read(silence)
                packet = mx.serial(mapping, 1, scene=second)
                if delay == 2:
                    with self.assertRaises(ooa.Error) as error:
                        reader.push(packet)
                    self.assertEqual(error.exception.status_name, "unsupported")
                    continue
                reader.push(packet)
                expected = [(0, 0)] * (2 * n)
                expected[n + 1] = (.375 / n, -.125 / n)
                self.check_pcm(reader.read(impulse), reader.metadata.bindings, expected, n)

    def test_sxml_delayed_decoder_and_seek(self):
        # At sample 79 the far tap first reaches A from the second snapshot.
        # A seek must reconstruct the encoder ramp and its input delay before decoding.
        seeks = ((80, 5), (30, 1), (93, 31), (47, 3), (62, 7), (0, 11))
        for omit, increase in product((False, True), repeat=2):
            scenes = dyn.delayed_scenes(omit=omit, increase=increase)
            with self.subTest(omit=omit, increase=increase), \
                    library.adm_multi_reader(mx.split_scenes(*scenes)) as reader:
                self.check_reads(reader, dyn.delayed_pcm(omit=omit, increase=increase), seeks)

    def read_live_snapshot(self, reader, scene, index, expected, size, *, restart=False):
        tracks = mx.TRACKS[::-1] if index % 2 else mx.TRACKS
        packet = reader.push(mx.serial({"TP_0001": tracks}, index, scene=scene))
        self.assertEqual(packet.status, "resynchronised" if restart else "presented")
        bindings = reader.metadata.bindings
        n = len(mx.SAMPLES)
        for start in range(0, n, size):
            pcm = array("f", (row[k] for row in mx.SAMPLES[start:start + size] for k in tracks))
            frame = reader.read(pcm)
            self.assertEqual(frame.epoch, packet.epoch)
            self.check_pcm(frame, bindings, expected, index * n + start)
        self.assertEqual(reader.remaining, 0)
        return bindings

    def test_live_delayed_decoder_and_track_move(self):
        for omit, size in product((False, True), (1, 7, len(mx.SAMPLES))):
            scenes = dyn.delayed_scenes(omit=omit)
            expected = dyn.delayed_pcm(omit=omit)
            with self.subTest(omit=omit, size=size), library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
                for index, scene in enumerate(scenes):
                    bindings = self.read_live_snapshot(reader, scene, index, expected, size)
                    if omit and index == 1:
                        # Neither output uses A now. Its current PCM feeds two later snapshots.
                        self.assertEqual([t.channel_id for b in bindings for t in b.matrix_terms], [chain.BUSES[1]] * 2)
                        self.assertEqual({bus.channel_id for b in bindings for bus in b.matrix_buses}, set(chain.BUSES))

    def test_live_delay_growth_and_resync(self):
        # Increasing the decoder delay from 6 to 48 would need discarded A.
        # A fresh full frame starts a new epoch with silent prehistory.
        scenes = dyn.delayed_scenes(increase=True)
        expected = dyn.delayed_pcm(increase=True)
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for index in range(2):
                self.read_live_snapshot(reader, scenes[index], index, expected, 4)
            with self.assertRaises(ooa.Error) as error:
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, 2, scene=scenes[2]))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                             ("unsupported", "reader"))
            expected = dyn.delayed_pcm(increase=True, restart=2)
            self.read_live_snapshot(reader, scenes[2], 2, expected, 1, restart=True)
            self.read_live_snapshot(reader, scenes[3], 3, expected, 3)
            reader.reset()
            self.read_live_snapshot(reader, scenes[2], 2, expected, 7, restart=True)

    def test_live_missing_samples_in_a_dormant_bus(self):
        # While A is unused, its new six-sample L delay leaves A[31:37] unavailable.
        # Ro reads A 48 samples later, so 84 needs a lost sample and 85 is usable.
        n = len(mx.SAMPLES)
        mapping = {"TP_0001": mx.TRACKS}
        silence = array("f", [0]) * (n * 6)
        first, second = silence[:], silence[:]
        left = mx.TRACKS.index(0)
        first[30 * 6 + left] = .125
        second[left] = second[19 * 6 + left] = .25
        for start in (84, 85):
            scenes = dyn.delayed_scenes(omit=True)
            a = block(scenes[1], chain.BUSES[0])
            a.find(f"matrix/coefficient[.='{mx.INPUTS[0]}']").set("delay", "0.125")
            ro = block(scenes[2], mx.MATRIX[1])
            ro.attrib.update(rtime=f"00:00:00.{start:05}S48000", duration=f"00:00:00.{3 * n - start:05}S48000")
            with self.subTest(start=start), library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
                for index, data in enumerate((first, second)):
                    reader.push(mx.serial(mapping, index, scene=scenes[index]))
                    reader.read(data)
                packet = mx.serial(mapping, 2, scene=scenes[2])
                if start == 84:
                    with self.assertRaises(ooa.Error) as error:
                        reader.push(packet)
                    self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                                     ("unsupported", "reader"))
                    continue
                reader.push(packet)
                expected = [(0, 0)] * (3 * n)
                expected[62] = ((.5 + 25 / n) / 4, 0)
                expected[85] = (0, -(.5 + 6 / n) / 16)
                self.check_pcm(reader.read(silence), reader.metadata.bindings, expected, 2 * n)
                self.assertEqual(reader.remaining, 0)

    def test_serial_dormant_input_identity(self):
        # Only B uses LFE. Both decoders read A exclusively.
        first, second = snapshot(0), snapshot(1)
        for scene in (first, second):
            for channel in mx.MATRIX:
                matrix = block(scene, channel).find("matrix")
                matrix.remove(matrix.find(f"coefficient[.='{chain.BUSES[1]}']"))
        second.find(f"audioObject/audioTrackUIDRef[.='{mx.UIDS[3]}']").text = "ATU_00000000"
        with self.assertRaises(ooa.Error) as file_error:
            library.adm_multi_reader(mx.split_scenes(first, second))
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            mapping = {"TP_0001": mx.TRACKS}
            reader.push(mx.serial(mapping, scene=first))
            reader.read(array("f", (row[k] for row in mx.SAMPLES for k in mx.TRACKS)))
            with self.assertRaises(ooa.Error) as live_error:
                reader.push(mx.serial(mapping, 1, scene=second))
        for error in (file_error, live_error):
            self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                             ("unsupported", "binding"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--library", required=True)
    parser.add_argument("--python-dir", required=True)
    args = parser.parse_args()
    from python_wrapper_tests import preload_sanitizer
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python_dir)
    import ooa

    library = ooa.Library(args.library)
    unittest.main(argv=[sys.argv[0]])

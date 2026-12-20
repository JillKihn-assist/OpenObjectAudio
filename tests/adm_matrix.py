# SPDX-License-Identifier: Apache-2.0
"""ADM Direct Matrix source identity, mixed PCM and DirectSpeakers rendering through libooa."""
import argparse
from array import array
from copy import deepcopy
from fractions import Fraction
import sys
import unittest
from xml.etree import ElementTree as ET

from fixtures import adm_matrix as mx


def matrix_block(root, side):
    channel = root.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[side]}']")
    return channel.find("audioBlockFormat")


def interleaved(rows=mx.SAMPLES, tracks=mx.TRACKS):
    return array("f", (row[k] for row in rows for k in tracks))


def updated_mix():
    # The next snapshot's gain acts immediately on the previous snapshot's last C sample.
    first = mx.expected(delayed=True)
    second = mx.expected(delayed=True, db=True, samples=mx.SAMPLES * 2)
    return first + second[len(first):]


def long_delay():
    root = mx.document()
    matrix_block(root, 0).find(f"matrix/coefficient[.='{mx.INPUTS[2]}']").set("delay", "1")
    # 48 samples of history span two 31-sample frames.
    source = mx.SAMPLES * 3
    samples = []
    for i, (left, right, centre, _, ls, rs) in enumerate(source):
        delayed = source[i - 48][2] if i >= 48 else 0
        samples.append((left - ls / 4 + .5 * delayed, right - centre / 4 + .75 * rs))
    return root, samples


class MatrixTests(unittest.TestCase):
    def check_bindings(self, meta, *, applied=False, db=False):
        centre_gain = 10 ** (-6 / 20) if db else .5
        coefficients = (((4, -.25), (2, centre_gain), (0, 1)), ((1, 1), (2, -.25), (5, .75)))
        self.assertEqual((meta.channels, meta.source_frames, meta.readable_frames),
                         (2 if applied else 6, len(mx.SAMPLES), len(mx.SAMPLES)))
        self.assertEqual(len(meta.bindings), 2)
        for side, b in enumerate(meta.bindings):
            self.assertEqual((b.pack_path, b.pack_instance, b.slot), ((mx.PACK, mx.STEREO), 0, side))
            self.assertEqual((b.matrix_channel_id, b.channel_id), (mx.MATRIX[side], mx.INPUTS[side]))
            source = (b.track_uid, b.physical_track, b.chna_row)
            if applied:
                self.assertEqual(source, (mx.UIDS[side], 2 - side, side))
                self.assertEqual((b.signal_id, b.matrix_terms), (b.physical_track, ()))
                continue
            self.assertEqual(source, (None, None, None))
            self.assertGreater(b.signal_id, meta.channels)
            self.assertEqual(len(b.matrix_terms), 3)
            for term, (k, gain) in zip(b.matrix_terms, coefficients[side]):
                self.assertEqual((term.channel_id, term.track_uid), (mx.INPUTS[k], mx.UIDS[k]))
                self.assertEqual((term.physical_track, term.chna_row), (mx.TRACKS.index(k) + 1, mx.ROWS.index(k)))
                self.assertEqual((term.transport_id, term.transport_track), (None, None))
                self.assertAlmostEqual(term.gain, gain, delta=1e-7)

    def check_pcm(self, frame, meta, samples, start, count, gain=1):
        self.assertEqual((frame.start_sample, frame.sample_count, frame.sample_rate), (start, count, 48000))
        self.assertCountEqual(frame.signal_ids, [b.signal_id for b in meta.bindings])
        elements = {e.id: e for e in frame.elements}
        self.assertEqual(len(elements), 2)
        for side, b in enumerate(meta.bindings):
            element = elements.pop(b.element_id)
            self.assertEqual((element.kind, element.signal_ids), ("adm_direct_speaker", (b.signal_id,)))
            speaker = element.adm_direct_speaker
            self.assertEqual((speaker.common_pack_id, speaker.azimuth, speaker.gain),
                             (mx.STEREO, (30, -30)[side], gain))
            plane = frame.plane(b.signal_id)
            self.assertEqual(len(plane), count)
            for i, value in enumerate(plane, start):
                self.assertAlmostEqual(value, samples[i][side], delta=1e-7, msg=f"side {side} sample {i}")

    def check_suffix(self, reader, samples, begin, request):
        reader.seek(begin)
        while (frame := reader.read(request)) is not None:
            self.assertGreater(frame.sample_count, 0)
            self.check_pcm(frame, reader.current_metadata, samples, begin, frame.sample_count)
            begin += frame.sample_count
        self.assertEqual(begin, len(samples))

    def test_matrix_and_precomputed_tracks(self):
        for bits, options in ((16, dict(legacy=True)), (24, {}), (32, dict(db=True)),
                              (24, dict(applied=True)), (16, dict(legacy=True, applied=True))):
            source = mx.wave(mx.document(**options), bits)
            db = options.get("db", False)
            samples = mx.expected(db=db)
            with self.subTest(bits=bits, options=options), library.adm_reader(source) as reader:
                meta = reader.metadata
                self.assertEqual(meta.bits_per_sample, bits)
                self.check_bindings(meta, applied=options.get("applied", False), db=db)
                start = 0
                for request in (1, 7, 13, 8192):
                    count = min(request, len(samples) - start)
                    self.check_pcm(reader.read(request), meta, samples, start, count)
                    start += count
                self.assertIsNone(reader.read())
                for epoch, offset in enumerate((17, 2, 30, 0), 1):
                    reader.seek(offset)
                    frame = reader.read()
                    self.assertEqual(frame.epoch, epoch)
                    self.check_pcm(frame, meta, samples, offset, len(samples) - offset)

    def test_object_timing_and_gain_after_row_gain(self):
        root = mx.document()
        obj = root.find("audioObject")
        obj.attrib.update(start="00:00:00.00002S48000", duration="00:00:00.00023S48000")
        ET.SubElement(obj, "gain").text = "0.25"
        # Lo crosses full scale before the object's gain. Preserve the intermediate peak.
        ET.SubElement(matrix_block(root, 0), "gain").text = "4"
        samples = tuple((4 * lo, ro) for lo, ro in mx.expected())
        with library.adm_reader(mx.wave(root)) as reader:
            before = reader.read()
            self.assertEqual((before.sample_count, before.planes), (2, ()))
            self.check_pcm(reader.read(), reader.metadata, samples, 2, 23, gain=.25)
            after = reader.read()
            self.assertEqual((after.start_sample, after.sample_count, after.planes), (25, len(samples) - 25, ()))
            reader.seek(9)
            self.check_pcm(reader.read(), reader.metadata, samples, 9, 16, gain=.25)

    def test_delay_per_coefficient(self):
        root = mx.document(delayed=True)
        lo = matrix_block(root, 0).findall("matrix/coefficient")
        ro = matrix_block(root, 1).findall("matrix/coefficient")
        # At 48 kHz: Lo.C = 1.5 → 1, Ro.C = 1.50048 → 2, Ls = 6, Rs = 0.48 → 0.
        lo[0].set("delay", "0.125")
        ro[1].set("delay", "0.03126")
        ro[2].set("delay", "0.01")
        samples = []
        for i, (left, right, _, _, _, rs) in enumerate(mx.SAMPLES):
            lo_c = mx.SAMPLES[i - 1][2] if i >= 1 else 0
            ro_c = mx.SAMPLES[i - 2][2] if i >= 2 else 0
            ls = mx.SAMPLES[i - 6][4] if i >= 6 else 0
            samples.append((left + .5 * lo_c - .25 * ls, right - .25 * ro_c + .75 * rs))
        with library.adm_reader(mx.wave(root)) as reader:
            delays = [tuple(t.delay_samples for t in b.matrix_terms) for b in reader.metadata.bindings]
            self.assertEqual(delays, [(6, 1, 0), (0, 2, 0)])
            for start, end in ((0, 3), (3, 4), (4, 9), (9, 11), (11, len(samples))):
                self.check_pcm(reader.read(end - start), reader.metadata, samples, start, end - start)
            self.assertIsNone(reader.read())
            for start in (10, 4, 30, 0):
                reader.seek(start)
                self.check_pcm(reader.read(), reader.metadata, samples, start, len(samples) - start)

        # The C impulse is at sample 2. Both delayed contributions reach the short object.
        root.find("audioObject").attrib.update(start="00:00:00.00003S48000", duration="00:00:00.00002S48000")
        with library.adm_reader(mx.wave(root)) as reader:
            before = reader.read()
            self.assertEqual((before.sample_count, before.planes), (3, ()))
            self.check_pcm(reader.read(), reader.metadata, samples, 3, 2)
            after = reader.read()
            self.assertEqual((after.start_sample, after.planes), (5, ()))
            reader.seek(4)
            self.check_pcm(reader.read(), reader.metadata, samples, 4, 1)

    def test_silent_centre(self):
        root = mx.document()
        # 100 seconds of physical history would exceed the default 16 MiB budget.
        matrix_block(root, 0).find(f"matrix/coefficient[.='{mx.INPUTS[2]}']").set("delay", "100000")
        self.reject(root, "limit_exceeded", "reader")
        centre = root.find(f"audioObject/audioTrackUIDRef[.='{mx.UIDS[2]}']")
        centre.text = "ATU_00000000"
        # Physical track 1 still contains the centre impulse. Neither output may include it.
        samples = tuple((left - ls / 4, right + .75 * rs) for left, right, _, _, ls, rs in mx.SAMPLES)
        with library.adm_reader(mx.wave(root)) as reader:
            for b in reader.metadata.bindings:
                term, = (t for t in b.matrix_terms if t.channel_id == mx.INPUTS[2])
                self.assertEqual((term.track_uid, term.physical_track, term.chna_row), (None, None, None))
            self.check_pcm(reader.read(), reader.metadata, samples, 0, len(samples))

    def test_decimal_half_sample_boundary(self):
        root = mx.document()
        for uid in root.findall("audioTrackUID"):
            uid.set("sampleRate", "100000")
        # Both values become the same binary64 number. Only the first is an exact tie.
        for side, delay in enumerate(("0.035", "3.5000000000000000001e-2")):
            matrix_block(root, side).find(f"matrix/coefficient[.='{mx.INPUTS[2]}']").set("delay", delay)
        pcm = array("f", [0]) * (len(mx.SAMPLES) * 6)
        pcm[mx.TRACKS.index(2)] = .25
        with library.adm_serial_reader(sample_rate=100000, channels=6) as reader:
            reader.push(mx.serial({"TP_0001": mx.TRACKS}, scene=root))
            frame = reader.read(pcm)
            for binding, offset, amplitude in zip(reader.metadata.bindings, (3, 4), (.125, -.0625)):
                self.assertEqual(binding.matrix_terms[1].delay_samples, offset)
                expected = array("f", [0]) * len(mx.SAMPLES)
                expected[offset] = amplitude
                self.assertEqual(frame.plane(binding.signal_id), expected)

    def check_transport_terms(self, meta, *, file):
        for b in meta.bindings:
            self.assertEqual((b.transport_id, b.transport_track), (None, None))
            self.assertEqual(len(b.matrix_terms), 3)
            for term in b.matrix_terms:
                k = mx.INPUTS.index(term.channel_id)
                key, tracks = next((key, t) for key, t in mx.TRANSPORTS.items() if k in t)
                self.assertEqual((term.transport_id, term.transport_track), (key, tracks.index(k) + 1))
                self.assertEqual((term.track_uid, term.physical_track), (mx.UIDS[k], mx.TRACKS.index(k) + 1))
                rows = [i for i in mx.ROWS if i in tracks]
                self.assertEqual(term.chna_row, rows.index(k) if file else None)

    def test_live_coefficient_update(self):
        samples = updated_mix()
        for multi in (False, True):
            transports = mx.TRANSPORTS if multi else {"TP_0001": mx.TRACKS}
            options = dict(transports={k: len(t) for k, t in transports.items()}) if multi else dict(channels=6)
            with self.subTest(multi=multi), library.adm_serial_reader(sample_rate=48000, **options) as reader:
                for index in (0, 1):
                    scene = mx.document(db=index == 1, delayed=True)
                    packet = reader.push(mx.serial(transports, index, scene=scene))
                    if multi:
                        self.check_transport_terms(reader.metadata, file=False)
                    for start, end in ((0, 1), (1, 7), (7, len(mx.SAMPLES))):
                        data = {}
                        for key, tracks in reversed(list(transports.items())):
                            # TP_0002 supplies a longer buffer. Only consumed samples enter history.
                            rows = mx.SAMPLES[start:] if key == "TP_0002" else mx.SAMPLES[start:end]
                            data[key] = interleaved(rows, tracks)
                        offset = index * len(mx.SAMPLES) + start
                        frame = (reader.read_multi(data, start_sample=offset, epoch=packet.epoch)
                                 if multi else reader.read(data["TP_0001"]))
                        self.check_pcm(frame, reader.metadata, samples, offset, end - start)
                    self.assertEqual(reader.remaining, 0)

    def test_multi_file_seek_and_coefficient_update(self):
        samples = updated_mix()
        with library.adm_multi_reader(mx.split_waves(change=True, delayed=True)) as reader:
            self.check_transport_terms(reader.metadata, file=True)
            for offset in (0, 30, 31, 9, 61):
                reader.seek(offset)
                while offset < len(samples):
                    frame = reader.read()
                    meta = reader.current_metadata
                    count = len(mx.SAMPLES) - offset % len(mx.SAMPLES)
                    self.check_pcm(frame, meta, samples, offset, count)
                    gain = .5 if offset < len(mx.SAMPLES) else 10 ** (-6 / 20)
                    centre = meta.bindings[0].matrix_terms[1]
                    self.assertAlmostEqual(centre.gain, gain, delta=1e-7)
                    self.assertEqual(centre.delay_samples, 1)
                    offset += count

    def test_timed_ramp_inherits_previous_snapshot(self):
        n = len(mx.SAMPLES)
        scenes = (mx.document(delayed=True), mx.document(delayed=True))
        for index, root in enumerate(scenes):
            root.set("version", "ITU-R_BS.2076-3")
            block = matrix_block(root, 0)
            block.attrib.update(audioBlockFormatID=f"AB_{mx.MATRIX[0][3:]}_{index + 1:08X}",
                                rtime=f"00:00:00.{index * n:05}S48000", duration=f"00:00:00.{n:05}S48000")
        second = matrix_block(scenes[1], 0)
        ET.SubElement(second, "gain").text = "2"
        second.find(f"matrix/coefficient[.='{mx.INPUTS[2]}']").set("gain", "-0.5")
        samples = list(mx.expected(delayed=True))
        for i, (left, right, centre, _, ls, rs) in enumerate(mx.SAMPLES):
            t = i / n
            # At i=0, the preceding C sample belongs to the previous copy of SAMPLES.
            lo = (1 + t) * (left + (.5 - t) * mx.SAMPLES[i - 1][2] - ls / 4)
            samples.append((lo, right - centre / 4 + .75 * rs))
        with library.adm_multi_reader(mx.split_scenes(*scenes)) as reader:
            self.check_suffix(reader, samples, n + 11, 7)
            self.check_suffix(reader, samples, n - 1, n)
        pcm = interleaved()
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for index, scene in enumerate(scenes):
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, index, scene=scene))
                self.check_pcm(reader.read(pcm), reader.metadata, samples, index * n, n)

    def test_live_delay_across_snapshots_and_reset(self):
        root, samples = long_delay()
        pcm = interleaved()
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for index in (0, 1, 2, 0):
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, index, scene=root))
                self.check_pcm(reader.read(pcm), reader.metadata, samples, index * len(mx.SAMPLES), len(mx.SAMPLES))
                if index == 2:
                    reader.reset()

    def test_increasing_delay_requires_history(self):
        root, delayed = long_delay()
        scenes = (mx.document(), mx.document(), root)
        start = 2 * len(mx.SAMPLES)
        samples = mx.expected() * 2 + tuple(delayed[start:])
        with library.adm_multi_reader(mx.split_scenes(*scenes)) as reader:
            for i in range(3):
                self.check_pcm(reader.read(), reader.current_metadata, samples, i * len(mx.SAMPLES), len(mx.SAMPLES))
            reader.seek(start)
            self.check_pcm(reader.read(5), reader.current_metadata, samples, start, 5)
        # The live stream has discarded the first frame.
        pcm = interleaved()
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for i in range(2):
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, i, scene=scenes[i]))
                reader.read(pcm)
            with self.assertRaises(ooa.Error) as error:
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, 2, scene=root))
            self.assertEqual(error.exception.status_name, "unsupported")

    def test_restored_term_needs_discarded_input(self):
        delayed = mx.document()
        matrix_block(delayed, 0).find("matrix/coefficient").set("delay", "0.125")
        unused = mx.document()
        matrix = matrix_block(unused, 0).find("matrix")
        matrix.remove(matrix.find(f"coefficient[.='{mx.INPUTS[4]}']"))
        # Ls is still present on the bus, but the middle snapshot drops its last tap.
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for i, scene in enumerate((delayed, unused)):
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, i, scene=scene))
                reader.read(interleaved())
            with self.assertRaises(ooa.Error) as error:
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, 2, scene=delayed))
            self.assertEqual(error.exception.status_name, "unsupported")

    def test_local_matrix_uses_final_clock_for_fraction_width(self):
        # A local timestamp can fit the scene even when adding the object
        # start a second time would produce an oversized denominator.
        origin = Fraction(1, 5000000003)
        begin = Fraction(101, 5000000039)

        def stamp(value):
            return f"00:00:00.{value.numerator:0{len(str(value.denominator))}}S{value.denominator}"

        def read(local, at):
            scene = mx.document()
            scene.find("audioObject").set("start", stamp(origin))
            matrix_block(scene, 0).attrib.update(rtime=stamp(at - origin), duration="00:00:00.00030S48000")
            doc = ET.fromstring(mx.serial({"TP_0001": mx.TRACKS}, scene=scene))
            if local:
                doc.find("frameHeader/frameFormat").set("timeReference", "local")
                block = matrix_block(doc.find("audioFormatExtended"), 0)
                del block.attrib["rtime"]
                block.set("lstart", stamp(at))
                block.set("lduration", block.attrib.pop("duration"))
            with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
                reader.push(ET.tostring(doc))
                binding = reader.metadata.bindings[0]
                reader.read(interleaved(mx.SAMPLES[:1]))
                frame = reader.read(interleaved(mx.SAMPLES[1:]))
                return binding.matrix_blocks, frame.plane(binding.signal_id)

        blocks, pcm = read(True, begin)
        self.assertEqual(blocks[0].begin_sample - blocks[0].begin_fraction, begin * 48000)
        self.assertEqual((blocks, pcm), read(False, begin))
        for local in (False, True):
            with self.assertRaises(ooa.Error) as error:
                read(local, origin + begin)
            self.assertEqual(error.exception.status_name, "unsupported")

    def test_delay_first_used_inside_new_snapshot(self):
        n = len(mx.SAMPLES)
        samples = list(mx.expected())
        for i, (left, right, centre, _, ls, rs) in enumerate(mx.SAMPLES):
            lo = left - ls / 4 + .5 * mx.SAMPLES[i - 6][2] if i >= 6 else 0
            samples.append((lo, right - centre / 4 + .75 * rs))
        for offset in (5, 6):
            scene = mx.document()
            block = matrix_block(scene, 0)
            block.attrib.update(rtime=f"00:00:00.{n + offset:05}S48000", duration=f"00:00:00.{n - offset:05}S48000")
            block.find(f"matrix/coefficient[.='{mx.INPUTS[2]}']").set("delay", "0.125")
            with self.subTest(offset=offset), library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
                reader.push(mx.serial({"TP_0001": mx.TRACKS}))
                reader.read(interleaved())
                packet = mx.serial({"TP_0001": mx.TRACKS}, 1, scene=scene)
                if offset < 6:
                    # One sample would have to come from the previous snapshot.
                    with self.assertRaises(ooa.Error) as error:
                        reader.push(packet)
                    self.assertEqual(error.exception.status_name, "unsupported")
                    continue
                reader.push(packet)
                for start, end in ((0, 4), (4, 7), (7, n)):
                    frame = reader.read(interleaved(mx.SAMPLES[start:end]))
                    self.check_pcm(frame, reader.metadata, samples, n + start, end - start)

    def test_live_delay_uses_output_speaker_window(self):
        n = len(mx.SAMPLES)
        transports = {"TP_0001": mx.TRACKS}
        scene = mx.document()
        scene.find("audioPackFormat/outputPackFormatIDRef").text = "AP_00011001"
        pack = ET.SubElement(scene, "audioPackFormat", audioPackFormatID="AP_00011001",
                             audioPackFormatName="Pair", typeLabel="0001")
        for channel in ("AC_00011001", mx.INPUTS[1]):
            ET.SubElement(pack, "audioChannelFormatIDRef").text = channel
        speaker = ET.SubElement(scene, "audioChannelFormat", audioChannelFormatID="AC_00011001",
                                audioChannelFormatName="Left", typeLabel="0001")
        lo = matrix_block(scene, 0)
        lo.find("outputChannelFormatIDRef").text = "AC_00011001"
        lo.find(f"matrix/coefficient[.='{mx.INPUTS[0]}']").set("delay", "0.0625")

        def active(index, start, end):
            block = ET.SubElement(speaker, "audioBlockFormat", audioBlockFormatID=f"AB_00011001_{index:08X}",
                                  rtime=f"00:00:00.{n + start:05}S48000", duration=f"00:00:00.{end - start:05}S48000")
            ET.SubElement(block, "position", coordinate="azimuth").text = "30"
            ET.SubElement(block, "position", coordinate="elevation").text = "0"
            return block

        # Three samples of delay. The first active output at offset 3 uses
        # the new input's first impulse. Offset 2 needs a discarded sample.
        for timed in (False, True):
            if timed:
                # The speaker also plays before the delayed matrix block starts.
                active(1, 0, 1)
                lo.attrib.update(rtime=f"00:00:00.{n + 1:05}S48000", duration=f"00:00:00.{n - 1:05}S48000")
            for offset in (2, 3):
                block = active(2, offset, n)
                packet = mx.serial(transports, 1, scene=scene)
                speaker.remove(block)
                with self.subTest(timed=timed, offset=offset), library.adm_serial_reader(sample_rate=48000, channels=6) as r:
                    r.push(mx.serial(transports))
                    r.read(interleaved())
                    if offset < 3:
                        with self.assertRaises(ooa.Error) as error:
                            r.push(packet)
                        self.assertEqual(error.exception.status_name, "unsupported")
                        continue
                    r.push(packet)
                    left, right = (b.signal_id for b in r.metadata.bindings)
                    if timed:
                        first = r.read(interleaved(mx.SAMPLES[:1]))
                        self.assertEqual(tuple(first.plane(left)), (0.,))
                    gap = r.read(interleaved(mx.SAMPLES[int(timed):offset]))
                    self.assertEqual(tuple(gap.signal_ids), (right,))
                    frame = r.read(interleaved(mx.SAMPLES[offset:]))
                    expected = tuple(mx.SAMPLES[i - 3][0] + row[2] / 2 - row[4] / 4
                                     for i, row in enumerate(mx.SAMPLES[offset:], offset))
                    self.assertEqual(tuple(frame.plane(left)), expected)
                    self.assertEqual(tuple(frame.plane(right)), tuple(row[1] for row in mx.expected()[offset:]))

    def test_nonfinite_delayed_input_is_rejected_for_any_read_size(self):
        scene = mx.document()
        block = matrix_block(scene, 0)
        block.attrib.update(rtime="00:00:00.00010S48000", duration="00:00:00.00021S48000")
        block.find("matrix/coefficient").set("delay", "0.125")
        # Ls[0] would reach Lo at sample 6, before the first active sample.
        samples = []
        for i, (left, right, centre, _, _, rs) in enumerate(mx.SAMPLES):
            lo = left + .5 * centre - mx.SAMPLES[i - 6][4] / 4 if i >= 10 else 0
            samples.append((lo, right - centre / 4 + .75 * rs))
        for size in (1, len(samples)):
            with self.subTest(size=size), library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
                reader.push(mx.serial({"TP_0001": mx.TRACKS}, scene=scene))
                bad = interleaved(mx.SAMPLES[:size])
                bad[mx.TRACKS.index(4)] = float("nan")
                with self.assertRaises(ooa.Error) as error:
                    reader.read(bad)
                self.assertEqual((error.exception.status_name, reader.remaining), ("corrupt", len(samples)))
                for start in range(0, len(samples), size):
                    frame = reader.read(interleaved(mx.SAMPLES[start:start + size]))
                    self.check_pcm(frame, reader.metadata, samples, start, size)

    def test_more_outputs_than_tracks(self):
        samples = tuple((2 * left, 2 * right, (left + right) / 2, (left - right) / 8,
                         (3 * left - right) / 4, (3 * right - left) / 4) for left, right, *_ in mx.SAMPLES)
        # The default 1 MiB budget includes PCM24 input, float32 interleaved input
        # and two copies of each of the six output planes.
        limit = (1 << 20) // (2 * (3 + 4) + 2 * 6 * 4)
        cycles = limit // len(samples) + 1
        expected = samples * cycles
        with library.adm_reader(mx.expansion(cycles)) as reader:
            bindings = reader.metadata.bindings
            self.assertEqual(tuple(b.channel_id for b in bindings), mx.INPUTS)
            self.assertEqual(tuple((t.channel_id, t.gain) for t in bindings[0].matrix_terms),
                             ((mx.INPUTS[0], 2), (mx.INPUTS[1], 0)))
            for start, end in ((0, limit), (limit, len(expected))):
                frame = reader.read(len(expected))
                self.assertEqual((frame.start_sample, frame.sample_count), (start, end - start))
                self.assertEqual(len(frame.planes), 6)
                for k, b in enumerate(bindings):
                    self.assertEqual(frame.plane(b.signal_id), array("f", (row[k] for row in expected[start:end])))
            self.assertIsNone(reader.read())

    def test_unrepresentable_mix_keeps_reader_position(self):
        root = mx.document()
        block = matrix_block(root, 1)
        # Each individual factor is representable. Together they overflow on R's impulse.
        ET.SubElement(block, "gain").text = "100000000000000000000"
        block.find("matrix/coefficient").set("gain", "100000000000000000000")
        with library.adm_reader(mx.wave(root)) as reader:
            self.check_pcm(reader.read(1), reader.metadata, mx.expected(), 0, 1)
            for _ in range(2):
                with self.assertRaises(ooa.Error) as error:
                    reader.read(1)
                self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"], reader.position),
                                 ("corrupt", "reader", 1))
            reader.seek(3)
            self.check_pcm(reader.read(1), reader.metadata, mx.expected(), 3, 1)

    def test_stereo_control(self):
        if not library.capabilities()["scene_render"]:
            self.skipTest("requires the scene renderer")
        for layout, width in (("2.0", 2), ("5.1", 6), ("7.1", 8), ("5.1.4", 10), ("7.1.4", 12)):
            with library.adm_reader(mx.reference()) as control, library.renderer(layout, sample_rate=48000) as renderer:
                reference = renderer.process(control.read())
                self.assertEqual(len(reference.planes), width)
                for channel, plane in enumerate(reference.planes):
                    for sample, row in zip(plane, mx.expected()):
                        self.assertAlmostEqual(sample, row[channel] if channel < 2 else 0, delta=1e-6)
            for applied in (False, True):
                source = mx.wave(mx.document(applied=applied))
                with self.subTest(layout=layout, applied=applied), library.adm_reader(source) as reader, \
                        library.renderer(layout, sample_rate=48000) as renderer:
                    start = 0
                    while (frame := reader.read_native(7)) is not None:
                        with frame:
                            block = renderer.process(frame)
                        self.assertEqual((block.delay_samples, len(block.planes)), (0, width))
                        for plane, expected in zip(block.planes, reference.planes):
                            self.assertEqual(plane, expected[start:reader.position])
                        start = reader.position
                    self.assertEqual(start, len(mx.SAMPLES))
                    self.assertIsNone(renderer.drain())

    def reject(self, root, status="corrupt", stage="binding"):
        with self.assertRaises(ooa.Error) as error:
            library.adm_reader(mx.wave(root))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]), (status, stage))

    def test_negative_infinity_db(self):
        root = mx.document()
        for term in root.findall(f".//coefficient[.='{mx.INPUTS[2]}']"):
            term.attrib.update(gainUnit="dB", gain="-inf")
        samples = tuple((left - ls / 4, right + .75 * rs) for left, right, _, _, ls, rs in mx.SAMPLES)
        with library.adm_reader(mx.wave(root)) as reader:
            for b in reader.metadata.bindings:
                centre, = (t for t in b.matrix_terms if t.channel_id == mx.INPUTS[2])
                self.assertEqual((centre.gain, centre.physical_track), (0, mx.TRACKS.index(2) + 1))
            self.check_pcm(reader.read(), reader.metadata, samples, 0, len(samples))

        root = mx.document()
        gain = ET.SubElement(matrix_block(root, 0), "gain", gainUnit="dB")
        gain.text = "-inf"
        with library.adm_reader(mx.wave(root)) as reader:
            samples = tuple((0, ro) for _, ro in mx.expected())
            self.check_pcm(reader.read(), reader.metadata, samples, 0, len(samples))
        gain.set("gainUnit", "linear")
        self.reject(root, stage="xml")

    def test_duplicate_block_importance(self):
        root = mx.document()
        block = matrix_block(root, 0)
        for _ in range(2):
            ET.SubElement(block, "importance").text = "10"
        self.reject(root)

    def test_invalid_input_or_output(self):
        root = mx.document()
        matrix_block(root, 0).find("matrix/coefficient").text = "AC_00010007"
        self.reject(root)
        root = mx.document()
        matrix_block(root, 0).find("outputChannelFormatIDRef").text = mx.INPUTS[1]
        self.reject(root)
        root = mx.document()
        root.find("audioPackFormat/outputPackFormatIDRef").text = "AP_00010001"
        self.reject(root)
        root = mx.document()
        root.find("audioTrackUID/audioPackFormatIDRef").text = "AP_00010003"
        self.reject(root)

    def test_precomputed_delay(self):
        samples = mx.expected(delayed=True)
        with library.adm_reader(mx.precomputed(delayed=True)) as reader:
            self.check_bindings(reader.metadata, applied=True)
            self.check_pcm(reader.read(), reader.metadata, samples, 0, len(samples))
            reader.seek(2)
            self.check_pcm(reader.read(3), reader.metadata, samples, 2, 3)
        for delay in ("-1", "NaN", "INF"):
            root = mx.document(applied=True)
            matrix_block(root, 0).find("matrix/coefficient").set("delay", delay)
            with self.subTest(delay=delay):
                self.reject(root)

    def test_shared_pack_with_precomputed_and_raw_tracks(self):
        with library.adm_reader(mx.precomputed(delayed=True, raw_centre=True)) as reader:
            frame = reader.read()
            bindings = reader.metadata.bindings
            self.assertEqual(tuple(b.physical_track for b in bindings), (2, 1, None, None))
            centre = [s[2] for s in mx.SAMPLES]
            for side, gain in enumerate((.5, -.25)):
                stored = array("f", (s[side] for s in mx.expected(delayed=True)))
                source = [0] + centre[:-1] if side == 0 else centre
                mixed = array("f", (gain * s for s in source))
                self.assertEqual(frame.plane(bindings[side].signal_id), stored)
                self.assertEqual(frame.plane(bindings[side + 2].signal_id), mixed)

    def test_coefficients(self):
        for attrs, status in ((dict(gainVar="centre"), "unsupported"), (dict(phase="90"), "unsupported"),
                              (dict(delay="-1"), "corrupt"), (dict(gain="nan"), "corrupt"),
                              (dict(gain="-inf", gainUnit="linear"), "corrupt"),
                              (dict(gain="-3", gainUnit="dBm"), "corrupt")):
            root = mx.document()
            coefficient = matrix_block(root, 0).find("matrix/coefficient")
            coefficient.attrib = attrs
            with self.subTest(attrs=attrs):
                self.reject(root, status)

    def test_timed_matrix_ramps_and_seek(self):
        samples = mx.timed_expected()
        with library.adm_reader(mx.wave(mx.timed())) as reader:
            lo, ro = reader.metadata.bindings
            self.assertEqual(len(lo.matrix_terms), 12)
            self.assertEqual([(b.first_term, b.term_count) for b in lo.matrix_blocks],
                             [(0, 3), (3, 3), (6, 3), (9, 3)])
            self.assertEqual(len(ro.matrix_terms), 3)
            _, ramp, short, step = lo.matrix_blocks
            self.assertEqual((ramp.begin_sample, ramp.begin_fraction, ramp.end_sample, ramp.end_fraction),
                             (9, Fraction(1, 2), 16, Fraction(3, 4)))
            self.assertEqual((ramp.interpolation_end_sample, ramp.interpolation_end_fraction),
                             (16, Fraction(3, 4)))
            self.assertEqual((short.interpolation_end_sample, short.interpolation_end_fraction),
                             (18, Fraction(1, 4)))
            self.assertEqual(step.interpolation_end_sample, 23)
            self.assertEqual((ramp.start_gain, ramp.gain, short.start_gain, short.gain), (1, 2, 2, .5))
            for block, start, end, delay in ((ramp, .5, -.5, 6), (short, -.5, .75, 1)):
                centre = lo.matrix_terms[block.first_term + 1]
                self.assertEqual((centre.track_uid, centre.delay_samples), (mx.UIDS[2], delay))
                self.assertEqual((centre.start_coefficient_gain, centre.coefficient_gain, centre.gain),
                                 (start, end, block.gain * end))

            for begin, request in ((0, 64), (0, 5), (16, 1), (11, 9), (22, 3)):
                self.check_suffix(reader, samples, begin, request)

    def test_invalid_timed_matrix(self):
        root = mx.timed()
        # A quarter-sample overlap is invisible after taking sample ceilings.
        matrix_block(root, 0).set("duration", "00:00:00.000035S192000")
        self.reject(root)
        root = mx.timed()
        root.find(".//jumpPosition").set("interpolationLength", "8S48000")
        self.reject(root)

    def test_final_sample_inside_fractional_fade(self):
        # The fade from sample 6 to just past 30 leaves a small, nonzero weight
        # on its first endpoint. A large initial gain makes the residual measurable.
        duration = "00050000000000000001"
        length = Fraction("0." + duration) * 48000
        expected = (length - 24) / length * 10**16 * Fraction(mx.SAMPLES[30][2])
        for fade in ("row", "coefficient"):
            root = mx.document()
            channel = root.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[0]}']")
            first = channel.find("audioBlockFormat")
            matrix = first.find("matrix")
            matrix[:] = [matrix.find(f"coefficient[.='{mx.INPUTS[2]}']")]
            second = deepcopy(first)
            first.attrib.update(rtime="00:00:00.00000", duration="00:00:00.000125")
            second.attrib.update(audioBlockFormatID=f"AB_{mx.MATRIX[0][3:]}_00000002",
                                 rtime="00:00:00.000125", duration=f"00:00:00.{duration}")
            channel.append(second)
            for block, gain in ((first, 10**16), (second, 0)):
                block.find("matrix/coefficient").set("gain", str(gain) if fade == "coefficient" else "1")
                if fade == "row":
                    ET.SubElement(block, "gain").text = str(gain)
            with self.subTest(fade=fade), library.adm_reader(mx.wave(root)) as reader:
                reader.seek(30)
                sample, = reader.read().plane(reader.metadata.bindings[0].signal_id)
                self.assertAlmostEqual(sample, float(expected), delta=1e-7)

    def test_row_gap_and_coefficient_identity(self):
        root = mx.timed()
        channel = root.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[0]}']")
        first, second, third, _ = channel.findall("audioBlockFormat")
        # Shorten the first block to open a gap on Lo only. The next block holds its target.
        first.set("duration", "00:00:00.00006S48000")
        # Move the centre term to the front. Its ramp still starts at the prior C coefficient.
        matrix = third.find("matrix")
        matrix[0], matrix[1] = matrix[1], matrix[0]
        samples = list(mx.timed_expected())
        for i in range(6, 16):
            left, _, _, _, ls, _ = mx.SAMPLES[i]
            lo = 0 if i < 9 else 2 * (left - .5 * mx.SAMPLES[i - 6][2] - ls / 4)
            samples[i] = lo, samples[i][1]
        with library.adm_reader(mx.wave(root)) as reader:
            self.check_suffix(reader, samples, 0, len(samples))
            self.check_suffix(reader, samples, 7, 4)
        # A different input has no continuous prior coefficient to interpolate from.
        second.find(f"matrix/coefficient[.='{mx.INPUTS[2]}']").text = mx.INPUTS[3]
        self.reject(root, "unsupported")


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

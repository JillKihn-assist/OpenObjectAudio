# SPDX-License-Identifier: Apache-2.0
"""ADM Direct Matrix source identity, mixed PCM and DirectSpeakers rendering through libooa."""
import argparse
from array import array
from copy import deepcopy
import sys
import unittest
from xml.etree import ElementTree as ET

from fixtures import adm_matrix as mx


def matrix_block(root, side):
    channel = root.find(f"audioChannelFormat[@audioChannelFormatID='{mx.MATRIX[side]}']")
    return channel.find("audioBlockFormat")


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
                self.assertAlmostEqual(value, samples[i][side], delta=1e-7)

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

    def test_silent_centre(self):
        root = mx.document()
        centre = root.find(f"audioObject/audioTrackUIDRef[.='{mx.UIDS[2]}']")
        centre.text = "ATU_00000000"
        # Physical track 1 still contains the centre impulse. Neither output may include it.
        samples = tuple((left - ls / 4, right + .75 * rs) for left, right, _, _, ls, rs in mx.SAMPLES)
        with library.adm_reader(mx.wave(root)) as reader:
            for b in reader.metadata.bindings:
                term, = (t for t in b.matrix_terms if t.channel_id == mx.INPUTS[2])
                self.assertEqual((term.track_uid, term.physical_track, term.chna_row), (None, None, None))
            self.check_pcm(reader.read(), reader.metadata, samples, 0, len(samples))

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
        for multi in (False, True):
            transports = mx.TRANSPORTS if multi else {"TP_0001": mx.TRACKS}
            options = dict(transports={k: len(t) for k, t in transports.items()}) if multi else dict(channels=6)
            with self.subTest(multi=multi), library.adm_serial_reader(sample_rate=48000, **options) as reader:
                samples = mx.expected() + mx.expected(db=True)
                for index in (0, 1):
                    packet = reader.push(mx.serial(transports, index, db=index == 1))
                    if multi:
                        self.check_transport_terms(reader.metadata, file=False)
                    for start, end in ((0, 7), (7, len(mx.SAMPLES))):
                        data = {key: array("f", (row[k] for row in mx.SAMPLES[start:end] for k in tracks))
                                for key, tracks in reversed(list(transports.items()))}
                        offset = index * len(mx.SAMPLES) + start
                        frame = (reader.read_multi(data, start_sample=offset, epoch=packet.epoch)
                                 if multi else reader.read(data["TP_0001"]))
                        self.check_pcm(frame, reader.metadata, samples, offset, end - start)
                    self.assertEqual(reader.remaining, 0)

    def test_multi_file_seek_and_fixed_bindings(self):
        samples = mx.expected() * 2
        with library.adm_multi_reader(mx.split_waves()) as reader:
            self.check_transport_terms(reader.metadata, file=True)
            for offset in (0, 30, 31, 9, 61):
                reader.seek(offset)
                frame = reader.read()
                count = len(mx.SAMPLES) - offset % len(mx.SAMPLES)
                self.check_pcm(frame, reader.current_metadata, samples, offset, count)
        with self.assertRaises(ooa.Error) as error:
            library.adm_multi_reader(mx.split_waves(change=True))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]), ("unsupported", "binding"))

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
        self.reject(mx.document(delayed=True), "unsupported")
        for delay in ("-1", "NaN", "INF"):
            root = mx.document(applied=True)
            matrix_block(root, 0).find("matrix/coefficient").set("delay", delay)
            with self.subTest(delay=delay):
                self.reject(root)

    def test_shared_pack_with_precomputed_and_raw_tracks(self):
        with library.adm_reader(mx.precomputed(delayed=False, raw_centre=True)) as reader:
            frame = reader.read()
            bindings = reader.metadata.bindings
            self.assertEqual(tuple(b.physical_track for b in bindings), (2, 1, None, None))
            for side, gain in enumerate((.5, -.25)):
                stored = array("f", (s[side] for s in mx.expected()))
                mixed = array("f", (gain * s[2] for s in mx.SAMPLES))
                self.assertEqual(frame.plane(bindings[side].signal_id), stored)
                self.assertEqual(frame.plane(bindings[side + 2].signal_id), mixed)
        with self.assertRaises(ooa.Error) as error:
            library.adm_reader(mx.precomputed(delayed=True, raw_centre=True))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                         ("unsupported", "binding"))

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

    def test_changing_matrix(self):
        root = mx.document()
        channel = root.find("audioChannelFormat")
        block = channel.find("audioBlockFormat")
        block.attrib.update(rtime="00:00:00.00000S48000", duration="00:00:00.00015S48000")
        second = deepcopy(block)
        second.attrib.update(audioBlockFormatID=f"AB_{mx.MATRIX[1][3:]}_00000002",
                             rtime="00:00:00.00015S48000", duration="00:00:00.00016S48000")
        second.find("matrix/coefficient").set("gain", "0.25")
        channel.append(second)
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

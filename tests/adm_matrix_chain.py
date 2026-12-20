# SPDX-License-Identifier: Apache-2.0
"""BS.2127-1 §5.2.6 Matrix allocation, stage provenance and delayed PCM through libooa."""
import argparse
from array import array
from copy import deepcopy
import sys
import unittest
from xml.etree import ElementTree as ET

from fixtures import adm_matrix as mx, adm_matrix_chain as chain


def block(root, channel):
    return root.find(f"audioChannelFormat[@audioChannelFormatID='{channel}']/audioBlockFormat")


def remove_selection(root):
    for tag in ("audioProgramme", "audioContent", "audioObject"):
        root.remove(root.find(tag))


def updated_decoder():
    root = chain.document()
    lo = block(root, mx.MATRIX[0])
    lo.find("gain").text = "1.5"
    matrix = lo.find("matrix")
    matrix[0].attrib.update(gain="-0.25", delay="0.04167")
    matrix[0], matrix[1] = matrix[1], matrix[0]
    return root


def continuous_pcm():
    # Lo changes immediately. Its first sample uses A and B from the preceding frame.
    buses = chain.encode(mx.SAMPLES * 2)
    rows = list(chain.decode(buses))
    for i in range(len(mx.SAMPLES), len(rows)):
        rows[i] = 1.5 * (buses[i - 1][0] - buses[i - 2][1] / 4), rows[i][1]
    return rows


class MatrixChainTests(unittest.TestCase):
    def check_binding(self, binding, form, side):
        self.assertEqual((binding.pack_path, binding.matrix_encode_pack_id, binding.slot),
                         ((chain.DECODE, mx.STEREO), chain.ENCODE, side))
        self.assertEqual((binding.matrix_channel_id, binding.channel_id), (mx.MATRIX[side], mx.INPUTS[side]))
        identity = binding.track_uid, binding.physical_track, binding.chna_row
        if form == "applied":
            self.assertEqual(identity, (mx.UIDS[side], 2 - side, side))
            self.assertEqual((binding.signal_id, binding.matrix_terms), (binding.physical_track, ()))
            return
        self.assertEqual(identity, (None, None, None))
        # Each tuple identifies a source, its coefficient and its delay in samples.
        enc = ((.5, ((4, -.5, 0), (2, .5, 1), (0, 1, 0))),
               (1.5, ((1, .5, 0), (2, -.25, 6), (5, .25, 3), (3, .125, 0))))
        gain, taps = ((.75, ((1, .5, 3), (0, 1, 1))), (.5, ((0, -.5, 6), (1, 1, 0))))[side]
        terms = iter(binding.matrix_terms)
        for index, (bus, coeff, delay) in enumerate(taps):
            if form == "encoded":
                term = next(terms)
                self.assertEqual((term.channel_id, term.track_uid, term.physical_track, term.chna_row),
                                 (chain.BUSES[bus], mx.UIDS[bus], 2 - bus, bus))
                self.assertEqual((term.encoding, term.gain, term.delay_samples), (None, gain * coeff, delay))
                continue
            row_gain, inputs = enc[bus]
            for k, weight, offset in inputs:
                term = next(terms)
                self.assertEqual((term.channel_id, term.track_uid, term.physical_track, term.chna_row),
                                 (mx.INPUTS[k], mx.UIDS[k], mx.TRACKS.index(k) + 1, mx.ROWS.index(k)))
                path = term.encoding
                self.assertEqual((path.channel_id, path.decode_term_index), (chain.BUSES[bus], index))
                self.assertEqual((path.coefficient_gain, path.block_gain, path.delay_samples),
                                 (weight, row_gain, offset))
                self.assertEqual((path.decode_coefficient_gain, path.start_decode_coefficient_gain,
                                  path.decode_delay_samples), (coeff, coeff, delay))
                total = coeff * row_gain * weight
                self.assertEqual((term.coefficient_gain, term.start_coefficient_gain, term.gain, term.delay_samples),
                                 (total, total, total * gain, offset + delay))
        self.assertIsNone(next(terms, None))

    def check_frame(self, frame, bindings, expected, start):
        self.assertEqual((frame.start_sample, frame.sample_rate), (start, 48000))
        self.assertGreater(frame.sample_count, 0)
        self.assertCountEqual(frame.signal_ids, [b.signal_id for b in bindings])
        elements = {e.id: e for e in frame.elements}
        self.assertEqual(len(elements), len(bindings))
        for slot, binding in enumerate(bindings):
            element = elements[binding.element_id]
            self.assertEqual((element.kind, element.signal_ids), ("adm_direct_speaker", (binding.signal_id,)))
            speaker = element.adm_direct_speaker
            self.assertEqual((speaker.common_pack_id, speaker.azimuth), (mx.STEREO, (30, -30)[binding.slot]))
            self.assertEqual(tuple(frame.plane(binding.signal_id)),
                             tuple(row[slot] for row in expected[start:start + frame.sample_count]))

    def check_reads(self, reader, expected):
        for epoch, (offset, request) in enumerate(((0, 128), (17, 5), (2, 1), (0, 7))):
            if epoch:
                reader.seek(offset)
            while (frame := reader.read(request)) is not None:
                self.assertEqual(frame.epoch, epoch)
                self.assertLessEqual(frame.sample_count, request)
                self.check_frame(frame, reader.current_metadata.bindings, expected, offset)
                offset += frame.sample_count
            self.assertEqual(offset, len(expected))

    def test_three_track_allocations(self):
        for form, channels in chain.FORMS.items():
            for link in chain.LINKS:
                with self.subTest(form=form, link=link), library.adm_reader(chain.wave(form, link)) as reader:
                    meta = reader.metadata
                    self.assertEqual((meta.channels, meta.readable_frames, len(meta.bindings)),
                                     (len(channels), len(mx.SAMPLES), 2))
                    for side, binding in enumerate(meta.bindings):
                        self.check_binding(binding, form, side)
                    self.check_reads(reader, chain.STEREO)

    def test_implicit_decoder_from_chna(self):
        for form in chain.FORMS:
            for link in chain.LINKS:
                scene = chain.document(form, link)
                remove_selection(scene)
                with self.subTest(form=form, link=link), library.adm_reader(chain.wave(form, scene=scene)) as reader:
                    self.assertEqual(len(reader.metadata.bindings), 2)
                    for side, binding in enumerate(reader.metadata.bindings):
                        self.assertEqual(binding.object_path, ())
                        self.check_binding(binding, form, side)
                    self.check_reads(reader, chain.STEREO)

    def test_two_decoders_need_a_selection(self):
        # Both decoders accept the same raw inputs. Even shared output
        # channels cannot establish which pack owns the presentation.
        alternate = "AP_00021006"
        for link in chain.LINKS:
            with self.subTest(link=link):
                scene = chain.document(link=link)
                decoder = deepcopy(scene.find(f"audioPackFormat[@audioPackFormatID='{chain.DECODE}']"))
                decoder.set("audioPackFormatID", alternate)
                scene.append(decoder)
                if link in ("decode", "both"):
                    encoder = scene.find(f"audioPackFormat[@audioPackFormatID='{chain.ENCODE}']")
                    ET.SubElement(encoder, "decodePackFormatIDRef").text = alternate
                scene.find("audioObject/audioPackFormatIDRef").text = alternate
                with library.adm_reader(chain.wave(scene=scene)) as reader:
                    self.assertEqual([b.pack_path[0] for b in reader.metadata.bindings], [alternate] * 2)
                    self.check_frame(reader.read(), reader.metadata.bindings, chain.STEREO, 0)
                remove_selection(scene)
                self.reject(scene, status="binding_unresolved")

    def test_unused_decoder_cannot_redirect_a_direct_pack(self):
        scene = mx.document()
        remove_selection(scene)
        unused = deepcopy(scene.find("audioPackFormat"))
        unused.set("audioPackFormatID", "AP_00021006")
        unused.remove(unused.find("inputPackFormatIDRef"))
        # The selected pack already has an output. A stray reference in
        # another pack cannot turn it into an encoding stage.
        ET.SubElement(unused, "encodePackFormatIDRef").text = mx.PACK
        scene.append(unused)
        with library.adm_reader(mx.wave(scene)) as reader:
            self.assertEqual([b.pack_path for b in reader.metadata.bindings], [(mx.PACK, mx.STEREO)] * 2)
            self.check_reads(reader, mx.expected())

    def test_two_buses_six_outputs(self):
        rows = chain.SURROUND
        for form in ("raw", "encoded"):
            with self.subTest(form=form), library.adm_reader(chain.surround(form)) as reader:
                signals = reader.metadata.bindings
                self.assertEqual(tuple(b.channel_id for b in signals), mx.INPUTS)
                frame = reader.read()
                self.assertEqual(len(frame.planes), 6)
                for binding, expected in zip(signals, zip(*rows)):
                    self.assertEqual(tuple(frame.plane(binding.signal_id)), expected)
                if library.capabilities()["scene_render"]:
                    with library.renderer("5.1", sample_rate=48000) as renderer:
                        output = renderer.process(frame)
                        self.assertEqual(tuple(map(tuple, output.planes)), tuple(zip(*rows)))

    def test_two_objects_share_a_timed_decoder(self):
        def expected(buses):
            rows = list(chain.decode(buses))
            for n in range(15, len(rows)):
                t = (n - 15) / 16
                a, b = buses[n - 1][0], buses[n - 3][1]
                lo = (.75 - .5 * t) * ((1 - .75 * t) * a + (.5 - t) * b)
                rows[n] = lo, rows[n][1]
            return rows

        partial = tuple(row[:2] + (0, 0) + row[4:] for row in mx.SAMPLES)
        rows = [raw + encoded for raw, encoded in zip(expected(chain.encode(partial)), expected(chain.ENCODED))]
        with library.adm_reader(chain.timed_pair()) as reader:
            raw, _, encoded, _ = reader.metadata.bindings
            for binding, size in ((raw, 7), (encoded, 2)):
                first, second = binding.matrix_blocks
                self.assertEqual((first.first_term, first.term_count, second.first_term, second.term_count),
                                 (0, size, size, size))
                self.assertEqual((second.begin_sample, second.interpolation_end_sample), (15, 31))
            # A moved from second to first. Its prior coefficient follows the channel.
            term = raw.matrix_terms[7]
            self.assertEqual((term.encoding.channel_id, term.encoding.decode_term_index), (chain.BUSES[0], 0))
            self.assertEqual((term.encoding.start_decode_coefficient_gain, term.encoding.decode_coefficient_gain),
                             (1, .25))
            self.assertEqual((term.start_coefficient_gain, term.coefficient_gain), (-.25, -.0625))
            self.check_reads(reader, rows)

    def test_multi_transport_history_and_seek(self):
        files = mx.split_scenes(chain.document(), updated_decoder())
        with library.adm_multi_reader(files) as reader:
            for term in reader.metadata.bindings[0].matrix_terms:
                k = mx.INPUTS.index(term.channel_id)
                transport, tracks = next((key, t) for key, t in mx.TRANSPORTS.items() if k in t)
                self.assertEqual((term.transport_id, term.transport_track, term.track_uid),
                                 (transport, tracks.index(k) + 1, mx.UIDS[k]))
            self.check_reads(reader, continuous_pcm())

    def check_transition(self, first, second, expected):
        n = len(mx.SAMPLES)
        with library.adm_multi_reader(mx.split_scenes(first, second)) as reader:
            self.check_reads(reader, expected)
            reader.seek(n)
            self.check_frame(reader.read(7), reader.current_metadata.bindings, expected, n)
        mapping = {"TP_0001": mx.TRACKS}
        pcm = array("f", (row[k] for row in mx.SAMPLES for k in mx.TRACKS))
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for index, scene in enumerate((first, second)):
                reader.push(mx.serial(mapping, index, scene=scene))
                self.check_frame(reader.read(pcm), reader.metadata.bindings, expected, index * n)
                self.assertEqual(reader.remaining, 0)

    def test_reordered_encoder_coefficients(self):
        second = chain.document()
        matrix = block(second, chain.BUSES[0]).find("matrix")
        matrix[0], matrix[1] = matrix[1], matrix[0]
        self.check_transition(chain.document(), second, chain.decode(chain.encode(mx.SAMPLES * 2)))

    def test_decoder_drops_one_bus_sharing_the_same_input(self):
        # Both buses use C with different gains and delays. Removing one
        # decoder tap leaves the physical sources of each output unchanged.
        first = chain.document()
        for bus in chain.BUSES:
            matrix = block(first, bus).find("matrix")
            matrix[:] = [term for term in matrix if term.text == mx.INPUTS[2]]
        buses = chain.encode([(0, 0, row[2], 0, 0, 0) for row in mx.SAMPLES * 2])
        n = len(mx.SAMPLES)
        for index, dropped in enumerate(chain.BUSES):
            with self.subTest(dropped=dropped):
                second = deepcopy(first)
                for output in mx.MATRIX:
                    matrix = block(second, output).find("matrix")
                    matrix.remove(matrix.find(f"coefficient[.='{dropped}']"))
                # Decode the entire history with the remaining bus, then take the new interval.
                remaining = [(0, b) if index == 0 else (a, 0) for a, b in buses]
                self.check_transition(first, second, chain.decode(buses)[:n] + chain.decode(remaining)[n:])

    def reject_changed_encoder(self, first, second):
        mapping = {"TP_0001": mx.TRACKS}
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            reader.push(mx.serial(mapping, scene=first))
            reader.read(array("f", (row[k] for row in mx.SAMPLES for k in mx.TRACKS)))
            with self.assertRaises(ooa.Error) as error:
                reader.push(mx.serial(mapping, 1, scene=second))
            self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]),
                             ("unsupported", "binding"))

    def test_live_encoder_silent_input_replaced_by_shared_uid(self):
        second = chain.document()
        ET.SubElement(second.find("audioContent"), "audioObjectIDRef").text = "AO_1002"
        obj = deepcopy(second.find("audioObject"))
        obj.set("audioObjectID", "AO_1002")
        second.append(obj)
        first = deepcopy(second)
        # AO_1001 retains C in the history. AO_1002's delayed buses were encoded with C silent.
        first.findall("audioObject")[1].find(f"audioTrackUIDRef[.='{mx.UIDS[2]}']").text = "ATU_00000000"
        self.reject_changed_encoder(first, second)

    def test_live_encoder_change_with_delayed_buses(self):
        # Delayed buses still carry the previous frame's encoder gain.
        changed = chain.document()
        block(changed, chain.BUSES[0]).find("gain").text = "2"
        self.reject_changed_encoder(chain.document(), changed)

    def test_live_decoder_change_and_track_move(self):
        samples = continuous_pcm()
        with library.adm_serial_reader(sample_rate=48000, channels=6) as reader:
            for index, tracks in enumerate((mx.TRACKS, tuple(reversed(mx.TRACKS)))):
                mapping = {"TP_0001": tracks}
                scene = updated_decoder() if index else chain.document()
                reader.push(mx.serial(mapping, index, scene=scene))
                for start, end in ((0, 2), (2, len(mx.SAMPLES))):
                    pcm = array("f", (row[k] for row in mx.SAMPLES[start:end] for k in tracks))
                    frame = reader.read(pcm)
                    self.check_frame(frame, reader.metadata.bindings, samples, index * len(mx.SAMPLES) + start)
                self.assertEqual(reader.remaining, 0)

    def test_native_render(self):
        if not library.capabilities()["scene_render"]:
            self.skipTest("requires the scene renderer")
        for layout, width in (("2.0", 2), ("5.1", 6), ("7.1", 8), ("5.1.4", 10)):
            with self.subTest(layout=layout), library.adm_reader(chain.wave()) as reader, \
                    library.renderer(layout, sample_rate=48000) as renderer:
                with reader.read_native() as frame:
                    output = renderer.process(frame)
                self.assertEqual((len(output.planes), output.delay_samples), (width, 0))
                self.assertEqual([s.name for s in renderer.speakers[:2]], ["front_left", "front_right"])
                for i, plane in enumerate(output.planes):
                    self.assertEqual(len(plane), len(chain.STEREO))
                    for value, row in zip(plane, chain.STEREO):
                        self.assertAlmostEqual(value, row[i] if i < 2 else 0, delta=1e-7)

    def reject(self, scene, form="raw", status="corrupt"):
        with self.assertRaises(ooa.Error) as error:
            library.adm_reader(chain.wave(form, scene=scene))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]), (status, "binding"))

    def test_pack_links_and_track_identity(self):
        root = chain.document()
        dec = root.find("audioPackFormat")
        dec.remove(dec.find("encodePackFormatIDRef"))
        self.reject(root)
        root = chain.document()
        root.find("audioPackFormat/encodePackFormatIDRef").text = chain.DECODE
        self.reject(root)
        root = chain.document()
        root.find("audioObject/audioPackFormatIDRef").text = chain.ENCODE
        self.reject(root, status="unsupported")
        root = chain.document()
        root.find("audioTrackUID/audioPackFormatIDRef").text = chain.DECODE
        self.reject(root)

    def test_stage_boundaries(self):
        root = chain.document()
        block(root, mx.MATRIX[1]).find("matrix/coefficient").text = mx.INPUTS[1]
        self.reject(root)
        root = chain.document("encoded")
        block(root, chain.BUSES[0]).find("matrix/coefficient").text = chain.BUSES[1]
        self.reject(root, "encoded")
        root = chain.document("applied")
        block(root, mx.MATRIX[1]).find("outputChannelFormatIDRef").text = mx.INPUTS[0]
        self.reject(root, "applied")
        root = chain.document()
        block(root, chain.BUSES[0]).attrib.update(rtime="00:00:00.00000S48000", duration="00:00:00.00015S48000")
        self.reject(root, status="unsupported")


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

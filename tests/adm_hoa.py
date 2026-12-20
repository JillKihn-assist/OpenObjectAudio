# SPDX-License-Identifier: Apache-2.0
"""ADM soundfield binding, exact sample intervals and AllRAD output through libooa."""
import argparse
from array import array
from copy import deepcopy
import math
import sys
import unittest
from xml.etree import ElementTree as ET

from fixtures import adm_hoa as hoa


# Python EAR 5bb17b4, weighted AllRAD, 51 Gauss-Legendre nodes x 102 azimuths.
# SN3D columns W,Y,Z,X of the 5.1.4 design, renormalised for first order by
# dividing by sqrt(sum(W² + (Y² + Z² + X²)/3)) over speakers (BS.2127-1 §9.3.1).
DECODE = (
    (.1787975839,  .2637986915, -.1973261027,  .2285634042),
    (.1787975839, -.2637986915, -.1973261027,  .2285634042),
    (.1146063353,  0,           -.1490105185,  .2151967129),
    (0,            0,            0,            0),
    (.3491350469,  .3785854102, -.3284716416, -.3668468426),
    (.3491350469, -.3785854102, -.3284716416, -.3668468426),
    (.1495464150,  .1435265940,  .2939597347,  .1461870486),
    (.1495464150, -.1435265940,  .2939597347,  .1461870486),
    (.1705888160,  .1734493223,  .3314809299, -.1230559359),
    (.1705888160, -.1734493223,  .3314809299, -.1230559359),
)


def normalized(norm):
    root = hoa.document(nested=True)
    if norm == "N3D":
        ET.SubElement(root.find("audioPackFormat"), "normalization").text = norm
    elif norm == "FuMa":
        for block in root.iter("audioBlockFormat"):
            ET.SubElement(block, "normalization").text = norm
    return root


class HoaTests(unittest.TestCase):
    def check_frame(self, frame, metadata, norm="sn3d", *, common=False, nested=False, shared=False):
        slots = range(4) if common else hoa.SLOTS
        codes = hoa.COMMON if common else hoa.AUTHORED
        objects = 2 if shared else 1
        self.assertEqual(len(metadata.bindings), 4 * objects)
        self.assertEqual(len(frame.elements), objects)
        self.assertEqual(frame.signal_ids, (1, 2, 3, 4))
        elements = {element.id: element for element in frame.elements}
        self.assertEqual(len(elements), objects)
        start = frame.start_sample
        rows = hoa.SAMPLES[start:start + frame.sample_count]
        for track, k in enumerate(hoa.TRACKS, 1):
            self.assertEqual(list(frame.plane(track)), [row[k] / 4 for row in rows])
        for index in range(objects):
            bindings = metadata.bindings[4 * index:4 * index + 4]
            element = elements.pop(bindings[0].element_id)
            self.assertEqual((element.kind, element.hoa_normalization), ("hoa", norm))
            self.assertEqual(len(element.hoa_components), 4)
            self.assertEqual(len(element.signal_ids), 4)
            signals = {c.acn: s for c, s in zip(element.hoa_components, element.signal_ids)}
            for slot, (binding, k) in enumerate(zip(bindings, slots)):
                track = hoa.TRACKS.index(k) + 1
                path = ("AP_00040001" if common else "AP_00041001",)
                if nested and k < 2:
                    path += ("AP_00041002",)
                self.assertEqual((binding.element_id, binding.pack_instance, binding.slot, binding.pack_path),
                                 (element.id, 0, slot, path))
                self.assertEqual((binding.channel_id.upper(), binding.track_uid.upper()),
                                 ("AC_" + codes[k], hoa.UIDS[k]))
                self.assertEqual((binding.signal_id, binding.physical_track, signals[k]), (track, track, track))
                # Live single-transport metadata numbers rows in the synthesized CHNA.
                rows = hoa.TRACKS if metadata.xml_carrier == "serial" else hoa.ROWS
                self.assertEqual(binding.chna_row, rows.index(k))
                if shared:
                    self.assertEqual(binding.object_path, ((f"AO_100{index + 1}", 0),))

    def test_file_bindings(self):
        for name, root, options in (
            ("shared", hoa.document(shared=True), dict(shared=True)),
            ("common", hoa.document(common=True), dict(common=True)),
            ("chna", None, dict(common=True)),
            ("serial", hoa.serial(), {}),
            *((norm, normalized(norm), dict(nested=True, norm=norm.lower())) for norm in ("SN3D", "N3D", "FuMa")),
        ):
            with self.subTest(name=name), library.adm_reader(hoa.wave(root)) as reader:
                start = 0
                while (frame := reader.read(3)) is not None:
                    self.assertEqual((frame.start_sample, frame.sample_rate), (start, 48000))
                    self.check_frame(frame, reader.metadata, **options)
                    start += frame.sample_count
                self.assertEqual(start, len(hoa.SAMPLES))

    def test_shared_channels_inherit_each_pack_path(self):
        root = hoa.document(shared=True)
        # Only the second object reaches the shared channels through an N3D parent.
        root.findall("audioObject")[1].find("audioPackFormatIDRef").text = "AP_00041002"
        parent = ET.SubElement(root, "audioPackFormat", audioPackFormatID="AP_00041002",
                               audioPackFormatName="Parent", typeLabel="0004", normalization="N3D")
        ET.SubElement(parent, "audioPackFormatIDRef").text = "AP_00041001"
        with library.adm_reader(hoa.wave(root)) as reader:
            norms = {e.id: e.hoa_normalization for e in reader.read().elements}
            self.assertEqual({b.object_path[0][0]: norms[b.element_id] for b in reader.metadata.bindings},
                             {"AO_1001": "sn3d", "AO_1002": "n3d"})

    def test_serial_pcm(self):
        with library.adm_serial_reader(sample_rate=48000, channels=4) as reader:
            reader.push(ET.tostring(hoa.serial()))
            for start, end in ((0, 5), (5, len(hoa.SAMPLES))):
                pcm = array("f", (row[k] / 4 for row in hoa.SAMPLES[start:end] for k in hoa.TRACKS))
                frame = reader.read(pcm)
                self.assertEqual((frame.start_sample, frame.sample_count), (start, end - start))
                self.check_frame(frame, reader.metadata)
            self.assertEqual(reader.remaining, 0)

    def test_one_soundfield_across_interfaces(self):
        xml = hoa.serial()
        header = xml.find("frameHeader")
        left = header.find("transportTrackFormat")
        left.attrib.update(numTracks="1", numIDs="1")
        right = ET.SubElement(header, "transportTrackFormat", transportID="TP_0002", numTracks="3", numIDs="3")
        for index, track in enumerate(list(left)[1:], 1):
            left.remove(track)
            track.set("trackID", str(index))
            right.append(track)
        layout = {"TP_0001": 1, "TP_0002": 3}
        with library.adm_serial_reader(sample_rate=48000, transports=layout) as reader:
            packet = reader.push(ET.tostring(xml))
            blocks = {"TP_0002": array("f", (row[k] / 4 for row in hoa.SAMPLES for k in hoa.TRACKS[1:])),
                      "TP_0001": array("f", (row[hoa.TRACKS[0]] / 4 for row in hoa.SAMPLES))}
            actual = reader.read_multi(blocks, start_sample=0, epoch=packet.epoch)
            with library.adm_reader(hoa.wave(hoa.document())) as reference:
                expected = reference.read()
                self.assertEqual((actual.elements, actual.planes), (expected.elements, expected.planes))

    def test_adjacent_snapshots(self):
        count = len(hoa.SAMPLES)
        pcm = array("f", (row[k] / 4 for row in hoa.SAMPLES for k in hoa.TRACKS))
        for clock, extend in (("local", False), ("total", False), ("local", True), ("total", True)):
            frames = [hoa.timed_frame(0, clock), hoa.timed_frame(1, clock, extend=extend)]
            with self.subTest(clock=clock, extend=extend), library.adm_serial_reader(sample_rate=48000, channels=4) as live:
                for i, xml in enumerate(frames):
                    live.push(ET.tostring(xml))
                    block = live.read(pcm)
                    self.assertEqual((block.start_sample, block.sample_count), (i * count, count))
                    self.assertEqual(len(block.elements[0].hoa_components), 4)
                with library.adm_reader(hoa.wave(frames[0], following=frames[1:])) as reader:
                    reader.seek(count)
                    replay = reader.read()
                    self.assertEqual((replay.start_sample, replay.elements, replay.planes),
                                     (count, block.elements, block.planes))

    def test_overlapping_extension(self):
        first = hoa.timed_frame(0, "total")
        overlap = hoa.timed_frame(1, "total", extend=True, offset=-1)
        with self.assertRaises(ooa.Error) as error:
            library.adm_reader(hoa.wave(first, following=[overlap]))
        self.assertEqual(error.exception.diagnostic["stage"], "timeline")

    def test_fractional_interval_and_seek(self):
        with library.adm_reader(hoa.wave(hoa.document(timed=True))) as reader:
            for start, count in ((0, 1), (1, 11), (12, 1), (11, 1), (0, 1), (4, 8)):
                if reader.position != start:
                    reader.seek(start)
                frame = reader.read()
                self.assertEqual((frame.start_sample, frame.sample_count, frame.epoch), (start, count, reader.epoch))
                if 1 <= start < 12:
                    self.check_frame(frame, reader.metadata)
                else:
                    self.assertEqual((frame.elements, frame.signal_ids, frame.planes), ((), (), ()))

    def test_render(self):
        if not library.capabilities()["scene_render"]:
            self.skipTest("requires the scene renderer")
        for norm, w, xyz in (("SN3D", 1, 1), ("N3D", 1, 1 / math.sqrt(3)), ("FuMa", math.sqrt(2), 1)):
            source = hoa.wave(normalized(norm))
            for native in (True, False):
                with self.subTest(norm=norm, native=native), library.adm_reader(source) as reader, \
                        library.renderer("5.1.4", sample_rate=48000) as renderer:
                    read = reader.read_native if native else reader.read
                    start = 0
                    while (frame := read(4096 if native else 3)) is not None:
                        if native:
                            with frame:
                                output = renderer.process(frame)
                        else:
                            output = renderer.process(frame)
                        self.assertEqual((len(output.planes), output.delay_samples, output.filter_tail), (10, 0, False))
                        for plane, coeffs in zip(output.planes, DECODE):
                            self.assertEqual(len(plane), reader.position - start)
                            for actual, row in zip(plane, hoa.SAMPLES[start:reader.position]):
                                expected = sum(a * b * c for a, b, c in zip(row, coeffs, (w, xyz, xyz, xyz))) / 4
                                self.assertAlmostEqual(actual, expected, delta=1e-6)
                        start = reader.position
                    self.assertEqual(start, len(hoa.SAMPLES))
                    self.assertIsNone(renderer.drain())

    def reject(self, root, status="unsupported", stage="timeline"):
        with self.assertRaises(ooa.Error) as error:
            library.adm_reader(hoa.wave(root))
        self.assertEqual((error.exception.status_name, error.exception.diagnostic["stage"]), (status, stage))

    def test_harmonic_indices(self):
        for order, degree in ((None, "0"), ("0", None), ("0", "1"), ("1", "-1"), ("-1", "0")):
            root = hoa.document()
            block = root.find(".//audioBlockFormat")
            for name, value in (("order", order), ("degree", degree)):
                if value is None:
                    block.remove(block.find(name))
                else:
                    block.find(name).text = value
            with self.subTest(order=order, degree=degree):
                self.reject(root, "corrupt")

    def test_mixed_order_limits(self):
        for norm, limit in (("SN3D", 31), ("FuMa", 3)):
            root = normalized(norm)
            block = root.find(".//audioBlockFormat")
            block.find("order").text = block.find("degree").text = str(limit)
            with self.subTest(norm=norm), library.adm_reader(hoa.wave(root)) as reader:
                element, = reader.read().elements
                self.assertCountEqual([c.acn for c in element.hoa_components], (1, 2, 3, (limit + 1) ** 2 - 1))
            block.find("order").text = str(limit + 1)
            self.reject(root)

    def test_parameters(self):
        for path, name, value in (("audioPackFormat", "nfcRefDist", "2"), (".//audioBlockFormat", "screenRef", "1"),
                                  (".//audioBlockFormat", "normalization", "N3D"), ("audioObject", "gain", "0.5")):
            root = hoa.document()
            ET.SubElement(root.find(path), name).text = value
            with self.subTest(name=name):
                self.reject(root)
        root = normalized("N3D")
        for block in root.iter("audioBlockFormat"):
            ET.SubElement(block, "normalization").text = "SN3D"
        self.reject(root)
        root = normalized("N3D")
        root.find("audioPackFormat").set("normalization", "N3D")
        self.reject(root, "corrupt", "binding")
        root = normalized("N3D")
        root.findall("audioPackFormat")[1].set("normalization", "SN3D")
        self.reject(root, stage="binding")
        root = hoa.document()
        block = root.find(".//audioBlockFormat")
        block.remove(block.find("order"))
        block.remove(block.find("degree"))
        ET.SubElement(block, "equation").text = "1"
        self.reject(root)

    def test_block_times(self):
        root = hoa.document(timed=True)
        # End 12 and end 11.5 select the same integer samples, but denote distinct intervals.
        root.find(".//audioBlockFormat").set("duration", "00:00:00.00023S96000")
        self.reject(root)
        root = hoa.document(timed=True)
        channel = root.find("audioChannelFormat")
        second = deepcopy(channel.find("audioBlockFormat"))
        second.set("audioBlockFormatID", f"AB_{hoa.AUTHORED[0]}_00000002")
        second.set("rtime", "00:00:00.00012S48000")
        second.set("duration", "00:00:00.00001S48000")
        channel.append(second)
        self.reject(root)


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

# SPDX-License-Identifier: Apache-2.0
"""MPEG-H HOA transports coded with FDP, at transport PCM and ACN/N3D level.

Every transport is an FD single-channel element with FDP. The same element
payloads are decoded twice: inside the HOA configuration (ACN/N3D output)
and, without the HOA extension, as a bed of SCEs (transport PCM). Both are
compared with references computed from the authored spectra: the integer
FDP reference for the transports, and the existing HOA fixture models
applied to that transport reference for the scene.
"""
import argparse
import sys
import unittest

from fixtures import mpegh_bed
from fixtures.mpegh_fd import N, bits
from fixtures.mpegh_fdp import Decoder, reference, taps
from fixtures import mpegh_hoa_fdp_vectors as vectors
from fixtures.mpegh_hoa_fdp import BEDS, PLANS, case
from mpegh_directions import read_nodes

ROM = NODES = None


class Sequence:
    def __init__(self, name, s1=(), s2=()):
        entries = getattr(vectors, name)
        self.name = name
        self.payloads = [bytes.fromhex(a) for a, _, _ in entries]
        self.plain = [bytes.fromhex(b) for _, b, _ in entries]
        self.frames = [f for _, _, f in entries]
        self.plan = PLANS[name]
        if s1:
            self.field, self.headers, self.expected = case(name, self.frames, s1, s2, NODES)


def hoa_reader(field):
    return library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=field.config())


def bed_reader(transports):
    cicp, sequence = BEDS[transports]
    return library.mpegh_reader(bed=True, input_mode='access_unit',
                                raw_config=mpegh_bed.config(cicp, sequence=sequence))


class Availability(unittest.TestCase):
    def test_first_flagged_transport(self):
        # Without the tables, HOA decoding stops at the first FDP flag.
        from fixtures.mpegh_hoa_fdp import FdpField
        field = FdpField(2, 0, 4, diff=1)
        first, second = Sequence('HOA_FDP_ACN').payloads[:2]
        with hoa_reader(field) as reader:
            block = reader.push(first)[1]
            self.assertEqual((block.channels, block.hoa_order, block.frames), (9, 2, N))
            with self.assertRaises(ooa.Error) as error:
                reader.push(second)
        self.assertEqual(error.exception.status_name, 'unsupported')
        d = error.exception.diagnostic
        self.assertEqual((d['message'], d['access_unit'], d['sample']), ('unsupported MPEG-H FDP', 1, N))


class Transports(unittest.TestCase):
    largest = {'transport': 0., 'acn': 0.}
    values = {'transport': 0, 'acn': 0}

    @classmethod
    def setUpClass(cls):
        cls.s1, cls.s2 = taps(ROM)

    @classmethod
    def tearDownClass(cls):
        print(f"\n{cls.values['transport']} transport values, largest error {cls.largest['transport']:.3g} "
              f"of 3e-8 + 1.2e-7 |x|; {cls.values['acn']} ACN values, largest {cls.largest['acn']:.3g}")

    def load(self, name):
        if PLANS[name].nodes and NODES is None:
            self.skipTest('requires OOA_MPEGH_HOA_NODES')
        return Sequence(name, self.s1, self.s2)

    def transports(self, seq):
        """Transport PCM: the same SCE payloads decoded as a bed."""
        count = len(seq.frames[0].channels)
        with bed_reader(count) as reader:
            blocks = list(reader.decode(seq.plain))
        want = seq.field.transport_pcm
        self.assertEqual(len(blocks) * N, len(want))
        for i, block in enumerate(blocks):
            self.assertEqual((block.access_unit, block.start_sample, block.frames, block.channels, block.independent),
                             (i, i * N, N, count, i in seq.plan.entries))
            for n in range(N):
                for ch in range(count):
                    x, y = block.pcm[count * n + ch], want[i * N + n][ch]
                    error = abs(x - y) / (3e-8 + 1.2e-7 * abs(y))
                    self.assertLessEqual(error, 1., f'{seq.name} AU {i}, sample {n}, transport {ch}')
                    self.largest['transport'] = max(self.largest['transport'], error)
        self.values['transport'] += count * N * len(blocks)
        return blocks

    def scene(self, seq):
        field = seq.field
        size = (field.order + 1)**2
        with hoa_reader(field) as reader:
            blocks = list(reader.decode(seq.payloads))
        self.assertEqual(len(blocks), len(seq.payloads))
        for i, block in enumerate(blocks):
            self.assertEqual((block.access_unit, block.start_sample, block.independent),
                             (i, i * N, i in seq.plan.entries))
            self.assertEqual((block.hoa_order, block.hoa_normalization, block.channels, block.frames),
                             (field.order, 'n3d', size, N))
        pcm = b''.join(b.pcm.tobytes() for b in blocks)
        peaks = mpegh_bed.compare('HOA', pcm, seq.expected, speakers=range(size))
        self.largest['acn'] = max(self.largest['acn'], max(peaks))
        self.values['acn'] += size * N * len(blocks)
        return blocks

    def predicted_lines(self, seq):
        decoder = Decoder(self.s1, self.s2, len(seq.frames[0].channels))
        return [[sum(1 for e in estimate if e) for estimate in decoder.spectra(f)[1]] for f in seq.frames]

    def check_prediction(self, seq):
        # FDP carries a large part of every flagged transport: per-line
        # estimates are non-zero exactly where the flag is set.
        lines = self.predicted_lines(seq)
        for k, indices in enumerate(seq.plan.indices):
            self.assertEqual([au[k] > 0 for au in lines], [i is not None for i in indices], (seq.name, k))
            self.assertTrue(all(au[k] >= 15 for au, i in zip(lines, indices) if i is not None), lines)
        # Without the estimates the same spectra are far from the decoded transports.
        plain = reference(seq.frames, [0] * 129, [0] * 129)
        for k in range(seq.field.transports):
            peak = max(abs(x[k] - y[k]) for x, y in zip(plain, seq.field.transport_pcm))
            self.assertGreater(peak, 1e-3, (seq.name, k))

    def run_case(self, name):
        seq = self.load(name)
        # mpegh_aac.py separately re-encodes both sets of SCEs byte for byte.
        self.assertEqual(len(seq.payloads), len(seq.headers))
        for payload, header in zip(seq.payloads, seq.headers):
            self.assertTrue(bits(payload).startswith(header))
        self.check_prediction(seq)
        transports = self.transports(seq)
        blocks = self.scene(seq)
        return seq, transports, blocks

    def test_ambient_acn_order_and_gains(self):
        # W fixed on transport 3. Transports 0, 1, 2 carry ACN 3, 1, 2, then
        # 0 and 1 swap coefficients in AU 3 while their FDP history continues.
        # Gain changes act on the transport after FDP. ACNs 4-8 stay silent.
        seq, _, blocks = self.run_case('HOA_FDP_ACN')
        for block in blocks:
            self.assertTrue(all(block.pcm[9 * n + k] == 0 for n in range(N) for k in range(4, 9)))
        with hoa_reader(seq.field) as reader:
            for au in seq.payloads[:2]:
                reader.push(au)
            reader.reset(epoch=0)
            self.assertEqual(list(reader.decode(seq.payloads)), blocks)

    def test_independent_access_units(self):
        # AU 3 is independent in both sequences. FDP has no flag there and
        # starts from an empty history. AUs 3-5 have equal payloads, so
        # from AU 4 the output no longer depends on AUs 0-2.
        entry, entry_t, entry_s = self.run_case('HOA_FDP_ENTRY')
        other, other_t, other_s = self.run_case('HOA_FDP_ENTRY_OTHER')
        self.assertEqual(entry.payloads[3:], other.payloads[3:])
        self.assertNotEqual(entry.payloads[1], other.payloads[1])
        self.assertNotEqual(entry_s[3].pcm, other_s[3].pcm)  # Overlap from AU 2.
        self.assertEqual([b.pcm for b in entry_s[4:]], [b.pcm for b in other_s[4:]])
        self.assertEqual([b.pcm for b in entry_t[4:]], [b.pcm for b in other_t[4:]])
        # Random access at AU 3 with one AU of preroll.
        for seq, transport, scene in ((entry, entry_t, entry_s), (other, other_t, other_s)):
            with hoa_reader(seq.field) as hoa, bed_reader(seq.field.transports) as bed:
                for reader, payloads, blocks in ((hoa, seq.payloads, scene), (bed, seq.plain, transport)):
                    tail = list(reader.decode(payloads[3:], preroll=1))
                    self.assertEqual([(b.start_sample, b.pcm) for b in tail],
                                     [(b.start_sample - 3 * N, b.pcm) for b in blocks[4:]])

    def test_direction_switches(self):
        # Transport 0 moves from direction 1 to 900 and transport 1 from 450
        # to 1 in AU 2. Transport 0 then carries vectors (AUs 3-4, without
        # FDP in AU 4) and returns to direction 900. FDP continues throughout.
        self.run_case('HOA_FDP_DIRECTIONS')

    def test_spatial_prediction_sources(self):
        # The prediction sources are the gain-corrected FDP transports.
        self.run_case('HOA_FDP_PREDICTION')


if __name__ == '__main__':
    from python_wrapper_tests import preload_sanitizer
    parser = argparse.ArgumentParser()
    parser.add_argument('library')
    parser.add_argument('python')
    parser.add_argument('--rom', help='libmpegh f7ff0ac decoder/ia_core_coder_rom.c of an OOA_MPEGH_FDP build')
    parser.add_argument('--nodes', help='900.txt of an OOA_MPEGH_HOA_NODES build')
    args = parser.parse_args()
    preload_sanitizer(args.library)
    sys.path.insert(0, args.python)
    import ooa
    library = ooa.Library(args.library)
    ROM = args.rom
    NODES = read_nodes(args.nodes) if args.nodes else None
    unittest.main(argv=sys.argv[:1], defaultTest=['Transports'] if ROM else ['Availability'])

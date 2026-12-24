# SPDX-License-Identifier: Apache-2.0
"""AC-4 direct objects with an explicit LFE. ETSI TS 103 190-2 §§6.2.1.11, 6.2.3.2–3, 6.2.8.4, table 60.

The substream codes n_objects_code full-band objects in the element that
objs_to_channel_mode() names and its LFE with mono_data(1) in front of the
element. The LFE is the substream's first object, also in OAMD. All
streams here are self-authored; the full-band signals are checked against
the same element coded without an LFE and the LFE against cosine sums and
against the LFE of a Part 1 5.1 element carrying the same bits.
"""
import struct
import sys
import unittest
from array import array
from dataclasses import replace

from ac4_mp4 import bits
import ac4_direct_substreams as d
import ac4_direct_substreams_mp4 as mp4
import ac4_objects_cli as objects
import ac4_surround_cli as surround
import ac4_switch_cli as switching

N = 2048
d.CODES.setdefault(0, 0)  # Table 60: code 0 with b_lfe is an LFE alone.

# Long-window SIMPLE spectra in one scale factor band, book 1.
# X[0] = 32 is the pulse the Part 1 5.1 tests use for their LFE.
SECTION = [(1, 4), (0, 5)]
WORDS = {'z': [(0b01111, 5), (120, 8)],   # X[0] = 32
         'a': [(0b01110, 5), (112, 8)],   # X[1] = 8
         'b': [(0b01010, 5), (108, 8)]}   # X[2] = -4
SPECTRUM = {'z': [(0, 32)], 'a': [(1, 8)], 'b': [(2, -4)], None: []}


def lfe_fields(word):
    # mono_data(1): sf_info_lfe() (max_sfb, 3 bits at N = 2048) and sf_data.
    if word is None:
        return [(0, 3), (100, 8), (0, 1)]
    return [(1, 3)] + SECTION + WORDS[word] + [(0, 1)]


def mono_fields(word):
    # mono element: codec mode, spec_frontend, b_long_frame, max_sfb (6 bits).
    if word is None:
        return [(0, 2), (1, 1), (0, 6), (100, 8), (0, 1)]
    return [(0, 2), (1, 1), (1, 6)] + SECTION + WORDS[word] + [(0, 1)]


def captured(fn, *args):
    # Reuse the full-band elements of the existing tests as field lists.
    saved = objects.bits, surround.bits
    objects.bits = surround.bits = list
    try:
        return fn(*args)
    finally:
        objects.bits, surround.bits = saved


def element_fields(count, word='a'):
    if count == 0:
        return []
    if count == 1:
        return mono_fields(word)
    return captured(objects.audio_data, count, 13)


def audio(count, lfe='z', word='a', explicit=True):
    """Payload of one substream: optional LFE, then the element."""
    return bits((lfe_fields(lfe) if explicit else []) + element_fields(count, word))


HEADER = [(1, 1), (1, 1), (0, 2), (1, 1), (0, 1), (1, 3), (0, 8)]


def lfe_oamd(independent, gain=20):
    # object_info_block(b_no_delta, b_dynamic_object = 0): active, basic
    # info and the extension flag. gain 20 codes -6 dB (table 101). The
    # same three bits reuse the basic info in a dependent block, or select
    # the default basic info in an independent one.
    if not independent or gain is None:
        return [(0, 1), (1, 1), (0, 1)]
    return [(0, 1), (0, 1), (0, 1), (0, 1), (gain, 6), (0, 1)]


def oamd(grid, independent=True, lfe=True, gain=20):
    fields = list(HEADER)
    if lfe:
        fields += lfe_oamd(independent, gain)
    for x, y in grid:
        fields += ([(0, 1), (1, 1), (x, 6), (y, 6), (0, 5), (3, 2), (0, 1)] if independent else [(0b0110, 4)])
    return bits(fields)


def grid(seq, count):
    return d.positions(seq, count)


def frame(seq, count, *, lfe='z', word='a', independent=True, oamd_independent=None, explicit=True,
          payload=None, metadata=None, oamd_bytes=None, objects_in_oamd=None, gain=20, compat=1, index=13):
    """One programme, one group, one direct object substream."""
    if oamd_independent is None:
        oamd_independent = independent
    if payload is None:
        payload = audio(count, lfe, word, explicit)
    if oamd_bytes is None:
        fb = count if objects_in_oamd is None else objects_in_oamd
        oamd_bytes = oamd(grid(seq, fb), oamd_independent, lfe=explicit, gain=gain)
    return d.group_frame(seq, [(payload, count, independent)], independent=independent, oamd=oamd_bytes,
                         oamd_independent=oamd_independent, lfe=(0,) if explicit else (), metadata=metadata,
                         compat=compat, index=index)


def lane_frame(seq, lanes, *, independent=True, lfe_lanes=(0,), gains=(20,), compat=1):
    """lanes: (payload, full-band count) per substream; LFE in lfe_lanes."""
    fields = list(HEADER)
    total = 0
    for k, (_, count) in enumerate(lanes):
        if k in lfe_lanes:
            fields += lfe_oamd(independent, gains[0])
        for x, y in grid(seq, total + count)[total:]:
            fields += ([(0, 1), (1, 1), (x, 6), (y, 6), (0, 5), (3, 2), (0, 1)] if independent else [(0b0110, 4)])
        total += count
    return d.group_frame(seq, [(p, n, independent) for p, n in lanes], independent=independent,
                         oamd=bits(fields), oamd_independent=independent, lfe=lfe_lanes, compat=compat)


def reference(words, n=N):
    return switching.reference([(n, SPECTRUM[w]) for w in words], full=n)


def first_sample(signal, threshold=1e-6):
    return next((i for i, x in enumerate(signal) if abs(x) > threshold), None)


# Six AUs: the LFE alone in AU 0, the object alone in AU 1, silence in
# AU 2, a restart in AU 3 with both, then the object and the LFE apart.
LFE_WORDS = ('z', None, None, 'z', None, 'z')
OBJ_WORDS = (None, 'a', None, 'b', 'a', None)
SYNC = (True, False, False, True, False, False)


def scenario(lfe_words=LFE_WORDS, obj_words=OBJ_WORDS, sync=SYNC, explicit=True, index=13):
    # The fields above suit transforms of 2048 and 1536 (codec index 3).
    return [frame(i, 1, lfe=lfe_words[i], word=obj_words[i], independent=sync[i], explicit=explicit, index=index)
            for i in range(len(sync))]


def fragmented(index, fraction):
    # The same six coded frames at codec index 3, each cut into F transmissions.
    out = []
    for i in range(len(SYNC)):
        lanes = [(audio(1, LFE_WORDS[i], OBJ_WORDS[i]), 1, SYNC[i])]
        out += mp4.transmissions(i * fraction, lanes, index, fraction, independent=SYNC[i],
                                 oamd=oamd(grid(i, 1), SYNC[i]), oamd_independent=SYNC[i], lfe=(0,))
    return out


class DirectLfeCli(unittest.TestCase):
    def decode(self, packets, *args, kind='ac4-objects', reject=False):
        report, pcm, error = d.run(TOOL, b''.join(packets), *args, kind=kind)
        if reject:
            self.assertIsNone(report, 'expected a refusal')
            return error
        self.assertIsNone(error)
        return report, pcm

    def test_lfe_and_object_per_signal(self):
        report, pcm = self.decode(scenario())
        self.assertEqual((report['profile'], report['channels'], report['objects'], report['frames'],
                          report.get('lfe_signal_index')), ('ac4_direct_objects_asf', 2, 2, 6 * N, 0))
        lfe, obj = pcm[0::2], pcm[1::2]
        # Each signal carries only its own excitation: signal 0 is the LFE.
        self.assertLess(max(abs(a - b) for a, b in zip(lfe, reference(LFE_WORDS))), 2e-8)
        self.assertLess(max(abs(a - b) for a, b in zip(obj, reference(OBJ_WORDS))), 2e-8)
        # The full-band object equals the same element coded without an LFE.
        _, alone = self.decode(scenario(explicit=False))
        self.assertEqual(obj, alone)
        self.assertEqual((first_sample(lfe), first_sample(obj)), (first_sample(reference(LFE_WORDS)),
                                                                  first_sample(reference(OBJ_WORDS))))
        self.assertLess(first_sample(lfe), N)
        self.assertGreaterEqual(first_sample(obj), N)

    def test_lfe_gain_and_delay_match_full_band(self):
        # The same spectrum as the LFE and as the object: identical PCM, so
        # the LFE path has the object's gain and delay.
        words = ('z', None, 'z', None)
        sync = (True, False, False, False)
        _, as_lfe = self.decode(scenario(words, (None,) * 4, sync))
        _, as_obj = self.decode(scenario((None,) * 4, words, sync))
        self.assertEqual(as_lfe[0::2], as_obj[1::2])
        self.assertEqual(max(map(abs, as_lfe[1::2])), 0)

    def test_lfe_matches_part1_lfe_channel(self):
        # Part 1 5.1 (mode 4, configuration 0) codes the same mono_data(1)
        # bits in its 5_X element. Both decoders must give the same LFE.
        _, channels = self.decode([surround.frame(4, 0)], kind='ac4-asf')
        _, pcm = self.decode([frame(0, 1, lfe='z', word=None)])
        self.assertEqual(pcm[0::2], channels[5::6])

    def test_element_widths(self):
        # Codes 1–4 with the LFE: signals are the LFE, then the element's
        # outputs in L, R, C, Ls, Rs order, each equal to the no-LFE stream.
        for count in (1, 2, 3, 5):
            with self.subTest(count=count):
                report, pcm = self.decode([frame(0, count, compat=1 if count < 5 else 2)])
                plain = self.decode([frame(0, count, explicit=False, compat=1 if count < 5 else 2)])[1]
                width = count + 1
                self.assertEqual((report['channels'], report.get('lfe_signal_index')), (width, 0))
                self.assertLess(max(abs(a - b) for a, b in zip(pcm[0::width], reference('z'))), 2e-8)
                for k in range(count):
                    self.assertEqual(pcm[k + 1::width], plain[k::count])

    def test_table_55_excludes_lfe(self):
        # md_compat 1 allows six tracks. Six full-band objects and the LFE
        # fit, seven full-band objects do not.
        six = [(audio(5), 5), (audio(1, explicit=False), 1)]
        self.assertEqual(self.decode([lane_frame(0, six)])[0]['channels'], 7)
        seven = [(audio(5, explicit=False), 5), (audio(2, explicit=False), 2)]
        self.assertIn('md_compat', self.decode([lane_frame(0, seven, lfe_lanes=())], reject=True))

    def test_unrestricted_level_keeps_decoder_output_limit(self):
        # At level 7 the limit comes from the output profile, not Table 55.
        for explicit in (False, True):
            with self.subTest(lfe=explicit):
                def packet(last):
                    lanes = [(audio(n, explicit=explicit and i == 0), n) for i, n in enumerate((5, 5, 5, last))]
                    return lane_frame(0, lanes, lfe_lanes=(0,) if explicit else (), compat=7)

                report, pcm = self.decode([packet(2)])
                self.assertEqual(report['channels'], 17 + explicit)
                self.assertEqual(report.get('lfe_signal_index'), 0 if explicit else None)
                _, pair = self.decode([frame(0, 2, explicit=False)])
                self.assertEqual(pcm[16 + explicit::17 + explicit], pair[1::2])
                self.assertIn('unsupported AC-4 direct object count', self.decode([packet(3)], reject=True))

    def test_candidate_readings(self):
        # n_objects_code 2 with b_lfe. Reading B (table 60): LFE + stereo
        # element, three OAMD objects. Reading A (the syntax loop's count,
        # LFE inside num_objects): LFE + mono element, two OAMD objects.
        # Reading C (table 60's total fed to objs_to_channel_mode): LFE +
        # 3.0 element, four OAMD objects. Only B parses here.
        b = frame(0, 2)
        a = frame(0, 2, payload=audio(1), objects_in_oamd=1)
        c = frame(0, 2, payload=audio(3), objects_in_oamd=3)
        self.decode([b])
        self.assertEqual(self.decode([a], reject=True), 'byte 0: truncated AC-4 ASF field')
        self.assertTrue(self.decode([c], reject=True).startswith('byte 0: '))

    def test_out_of_scope(self):
        # An LFE alone has no LFE-first layout, an LFE in a later substream
        # no signal-0 position. Both stay refused with explicit diagnostics.
        self.assertIn('without full-band objects', self.decode([frame(0, 0)], reject=True))
        lanes = [(audio(1, lfe=None, explicit=False), 1), (audio(1, word='b'), 1)]
        self.assertIn('LFE outside the first object substream',
                      self.decode([lane_frame(0, lanes, lfe_lanes=(1,))], reject=True))
        for kind in ('ac4-asf', 'ac4-ajoc-core'):
            self.assertTrue(self.decode([frame(0, 1)], kind=kind, reject=True).startswith('byte 0: unsupported'))

    def test_damaged_lfe(self):
        packets = scenario()
        offset = sum(map(len, packets[:2]))
        damaged = frame(2, 1, lfe='z', word=None, independent=False,
                        payload=bits(lfe_fields('z'))[:-1])
        self.assertEqual(self.decode(packets[:2] + [damaged] + packets[3:], reject=True),
                         f'byte {offset}: truncated AC-4 ASF field')

    def test_lanes_with_lfe_in_first(self):
        # A1's group of two substreams, the first now with an LFE. The
        # second lane and the first lane's object match the single streams.
        words = (('a', None, 'a', 'a'), (None, 'b', 'b', None))
        lfes = ('z', 'z', None, 'z')
        sync = (True, False, False, True)
        packets = [lane_frame(i, [(audio(1, lfes[i], words[0][i]), 1), (audio(1, word=words[1][i], explicit=False), 1)],
                              independent=sync[i]) for i in range(4)]
        report, pcm = self.decode(packets)
        self.assertEqual((report['channels'], report.get('lfe_signal_index')), (3, 0))
        self.assertLess(max(abs(a - b) for a, b in zip(pcm[0::3], reference(lfes))), 2e-8)
        self.assertLess(max(abs(a - b) for a, b in zip(pcm[1::3], reference(words[0]))), 2e-8)
        self.assertLess(max(abs(a - b) for a, b in zip(pcm[2::3], reference(words[1]))), 2e-8)
        # Physical slots follow the declaration at independent frames.
        moved = [d.group_frame(i, [(audio(1, lfes[i], words[0][i]), 1, sync[i]),
                                   (audio(1, word=words[1][i], explicit=False), 1, sync[i])],
                               independent=sync[i], oamd=lane_oamd(i, sync[i]), oamd_independent=sync[i],
                               lfe=(0,), slots=[3, 2]) for i in range(4)]
        self.assertEqual(self.decode(moved)[1], pcm)
        # Code 0 with b_lfe: the first substream carries the LFE alone.
        alone = [(audio(0, 'z'), 0), (audio(1, word='a', explicit=False), 1)]
        report, pcm = self.decode([lane_frame(0, alone)])
        self.assertEqual((report['channels'], report.get('lfe_signal_index')), (2, 0))
        self.assertLess(max(abs(a - b) for a, b in zip(pcm[0::2], reference('z'))), 2e-8)
        self.assertLess(max(abs(a - b) for a, b in zip(pcm[1::2], reference('a'))), 2e-8)


class DirectLfeFragments(DirectLfeCli):
    def test_fragments_and_mp4_match_whole_frames(self):
        whole_report, whole = self.decode(scenario(index=3))
        self.assertEqual((whole_report['stage'], whole_report.get('lfe_signal_index')), ('resampled_imdct', 0))
        for index, fraction in ((8, 2), (11, 4)):
            with self.subTest(index=index, fraction=fraction):
                parts = fragmented(index, fraction)
                report, pcm = self.decode(parts)
                self.assertEqual((report['rate_fraction'], report['transmission_frames'], report['frames'],
                                  report.get('lfe_signal_index')), (fraction, 6 * fraction, whole_report['frames'], 0))
                self.assertEqual(pcm, whole)
                dsi = mp4.group_dsi(index, fraction, entries=((0, None, 0b0100),))
                self.assertEqual(self.decode([mp4.track(parts, index, fraction, dsi=dsi)], '--coded-stream', '1')[1],
                                 whole)


def lane_oamd(seq, independent):
    return oamd(grid(seq, 2), independent)


class DirectLfeQmf(DirectLfeCli):
    def test_qmf_signals(self):
        # Every signal passes its own bank. The LFE and an object with the
        # same IMDCT signal therefore give the same QMF output, and the
        # object matches the no-LFE stream.
        report, pcm = self.decode(scenario(), kind='ac4-objects-qmf')
        self.assertEqual((report['stage'], report['channels'], report.get('lfe_signal_index')), ('direct_qmf', 2, 0))
        _, plain = self.decode(scenario(explicit=False), kind='ac4-objects-qmf')
        self.assertEqual(pcm[1::2], plain)
        words = ('z', None, 'z', None)
        sync = (True, False, False, False)
        _, as_lfe = self.decode(scenario(words, (None,) * 4, sync), kind='ac4-objects-qmf')
        _, as_obj = self.decode(scenario((None,) * 4, words, sync), kind='ac4-objects-qmf')
        self.assertEqual(as_lfe[0::2], as_obj[1::2])


def updates(block):
    return [(u.signal_index, u.sample_offset, u.active, round(u.gain, 6), u.x, u.y) for u in block.object_updates]


class DirectLfeHost(unittest.TestCase):
    def decode(self, packets, chunk=None, **options):
        stream = b''.join(packets)
        chunks = [stream] if chunk is None else [stream[i:i + chunk] for i in range(0, len(stream), chunk)]
        with library.ac4_reader(direct_objects=True, bind_oamd=True, **options) as reader:
            return list(reader.decode(chunks))

    def opted_in(self):
        if not library.capabilities().get('ac4_direct_lfe'):
            with self.assertRaises(ooa.CapabilityError):
                library.ac4_reader(direct_objects=True, direct_lfe=True)
            self.skipTest('library without ac4_direct_lfe')
        return {'direct_lfe': True}

    def test_option_requires_direct_objects(self):
        with self.assertRaises(ValueError):
            library.ac4_reader(direct_lfe=True)
        with self.assertRaises(ValueError):
            library.ac4_reader(ajoc='core', direct_lfe=True)
        with self.assertRaises(TypeError):
            library.ac4_reader(direct_objects=True, direct_lfe=1)

    def test_lfe_first_binding(self):
        options = self.opted_in()
        blocks = self.decode(scenario(), **options)
        self.assertEqual([(b.channels, b.object_count, b.lfe_first) for b in blocks], [(2, 2, True)] * 6)
        pcm = [x for b in blocks for x in b.pcm]
        self.assertLess(max(abs(a - b) for a, b in zip(pcm[0::2], reference(LFE_WORDS))), 2e-8)
        gain = 10 ** (-6 / 20)
        # Signal 0 takes the LFE's gain and no render fields, signal 1 the object's.
        first = updates(blocks[0])
        self.assertEqual([u[:3] for u in first], [(0, 0, True), (1, 0, True)])
        self.assertAlmostEqual(first[0][3], gain, places=6)
        self.assertEqual(first[0][4:], (0.0, 0.0))
        self.assertEqual(first[1][3], 1.0)
        x, y = grid(0, 1)[0]
        self.assertEqual((round(first[1][4] * 62), round(first[1][5] * 62)), (x, y))
        # Dependent AUs reuse each signal's own state; AU 3 resends.
        self.assertAlmostEqual(updates(blocks[1])[0][3], gain, places=6)
        x3, y3 = grid(3, 1)[0]
        self.assertEqual((round(updates(blocks[3])[1][4] * 62), round(updates(blocks[3])[1][5] * 62)), (x3, y3))
        # The full-band PCM and updates equal the no-LFE stream's, renumbered,
        # and a group without an LFE keeps the full-band layout.
        plain = self.decode(scenario(explicit=False))
        self.assertEqual(self.decode(scenario(explicit=False), **options), plain)
        for block, single in zip(blocks, plain):
            self.assertFalse(single.lfe_first)
            self.assertEqual(block.pcm[1::2], single.pcm)
            self.assertEqual([u[1:] for u in updates(block) if u[0] == 1], [u[1:] for u in updates(single)])
        if not library.capabilities().get('ac4_direct_qmf'):
            return
        qmf = self.decode(scenario(), direct_qmf=True, **options)
        self.assertEqual([(b.lfe_first, updates(b)) for b in qmf], [(True, updates(b)) for b in blocks])
        plain_qmf = self.decode(scenario(explicit=False), direct_qmf=True)
        self.assertEqual([x for b in qmf for x in b.pcm[1::2]], [x for b in plain_qmf for x in b.pcm])

    def test_short_buffers_reset_and_recovery(self):
        options = self.opted_in()
        packets = scenario()
        blocks = self.decode(packets, **options)
        self.assertEqual([b.pcm for b in self.decode(packets, chunk=3, **options)], [b.pcm for b in blocks])
        damaged = frame(2, 1, lfe='z', word=None, independent=False, payload=bits(lfe_fields('z'))[:-1])
        with library.ac4_reader(direct_objects=True, bind_oamd=True, **options) as reader:
            for packet in packets[:2]:
                reader.push(packet)
            with self.assertRaises(ooa.Error) as failed:
                reader.push(damaged)
            diagnostic = failed.exception.diagnostic
            self.assertEqual((failed.exception.status_name, diagnostic['access_unit'], diagnostic['byte']),
                             ('corrupt', 2, sum(map(len, packets[:2]))))
            # Reset keeps the option. AU 3 restarts both signals.
            reader.reset(epoch=4)
            recovered = list(reader.decode(packets[3:]))
        self.assertEqual([(b.epoch, b.access_unit, b.start_sample) for b in recovered[:1]], [(4, 0, 0)])
        self.assertEqual([b.pcm for b in recovered], [b.pcm for b in blocks[3:]])
        self.assertEqual([b.object_updates for b in recovered], [b.object_updates for b in blocks[3:]])

    def test_default_reader_keeps_full_band_layout(self):
        # A refused LFE must leave no PCM, timestamps or updates in a new epoch.
        plain = scenario(explicit=False)
        with library.ac4_reader(direct_objects=True, bind_oamd=True, epoch=4) as reader:
            fresh = list(reader.decode(plain))
        with library.ac4_reader(direct_objects=True, bind_oamd=True) as reader:
            with self.assertRaises(ooa.Error) as failed:
                reader.push(scenario()[0])
            diagnostic = failed.exception.diagnostic
            self.assertEqual((failed.exception.status_name, diagnostic['stage'], diagnostic['access_unit'],
                              diagnostic['byte']), ('unsupported', 'base', 0, 0))
            reader.reset(epoch=4)
            self.assertEqual(list(reader.decode(plain)), fresh)


# Front-left and front-right room corners, the two ends of the X axis.
LEFT, RIGHT = (0, 0), (62, 0)
# The objects swap sides at the restart in AU 2. AUs 1 and 3 reuse every
# signal's OAMD, so a dependent frame has to keep each signal's own side.
PAIR_UNITS = ((LEFT, RIGHT, True), (LEFT, RIGHT, False), (RIGHT, LEFT, True), (RIGHT, LEFT, False))
SCENE_LAYOUTS = {'2.0': 2, '5.1': 6, '7.1.4': 12}


def pair_scenario(explicit=True):
    """The LFE (X[0] = 32, -6 dB) and the M/S stereo element as two objects."""
    return [frame(i, 2, independent=sync, explicit=explicit, oamd_bytes=oamd([a, b], sync, lfe=explicit))
            for i, (a, b, sync) in enumerate(PAIR_UNITS)]


def pair_programs(seq, independent=True):
    """ID 1: the LFE and the pair. ID 2: the same pair without an LFE, mirrored.

    Substreams: presentations 0 and 1, ID 1's OAMD 2 and audio 3, ID 2's
    OAMD 4 and audio 5. One substream per group, index 13, 48 kHz.
    """
    sync = int(independent)
    toc = [(2, 2), (seq, 10), (0, 1), (1, 1), (13, 4), (sync, 1), (0, 1), (1, 1), (0, 3), (0, 1), (0, 1)]
    for p, identifier in enumerate((1, 2)):
        toc += [(1, 1), (2, 2), (1, 3), (1, 1), (identifier, 2), (0, 1), (0, 10), (0, 1), (p, 3), (0, 2),
                (0, 1), (sync, 1), (p, 2)]
    toc += d.group_bits([(None, 2, independent)], [3], 2, independent, 1, lfe=(0,))
    toc += d.group_bits([(None, 2, independent)], [5], 4, independent, 1)
    a, b = PAIR_UNITS[seq][:2]
    pres = bits([(0, 1), (96, 7), (0, 1), (1, 5), (0, 4)])
    md = bits([(0, 4), (1, 7), (0, 3)])
    payloads = [pres, pres, oamd([a, b], independent)]
    payloads += [struct.pack('>H', len(audio(2)) << 1) + audio(2) + md]
    payloads += [oamd([b, a], independent, lfe=False)]
    payloads += [struct.pack('>H', len(audio(2, explicit=False)) << 1) + audio(2, explicit=False) + md]
    return d.packet(toc, payloads)


class DirectLfeScene(unittest.TestCase):
    """The direct LFE through Python reading and ooa.ac4_scene rendering."""

    def setUp(self):
        if not library.capabilities().get('ac4_direct_lfe'):
            self.skipTest('library without ac4_direct_lfe')

    def decode(self, packets, **options):
        with library.ac4_reader(direct_objects=True, bind_oamd=True, **options) as reader:
            return list(reader.decode([b''.join(packets)]))

    def test_reader_binding(self):
        blocks = self.decode(pair_scenario(), direct_lfe=True)
        plain = self.decode(pair_scenario(explicit=False))
        self.assertEqual([(b.access_unit, b.start_sample, b.channels, b.object_count, b.lfe_first) for b in blocks],
                         [(i, i * N, 3, 3, True) for i in range(4)])
        self.assertEqual([(b.channels, b.lfe_first) for b in plain], [(2, False)] * 4)
        gain = 10 ** (-6 / 20)
        for i, (block, single) in enumerate(zip(blocks, plain)):
            with self.subTest(au=i):
                # Declaration order: the LFE, then the element's first and
                # second outputs. Only signal 0 has no coordinates.
                lfe, first, second = block.object_updates
                self.assertEqual([(u.signal_index, u.sample_offset, u.ramp_samples, u.active)
                                  for u in block.object_updates], [(k, 0, 0, True) for k in range(3)])
                self.assertAlmostEqual(lfe.gain, gain, places=6)
                self.assertEqual((lfe.x, lfe.y, lfe.z), (0.0, 0.0, 0.0))
                a, b = PAIR_UNITS[i][:2]
                self.assertEqual([(u.gain, round(u.x * 62), round(u.y * 62), u.z) for u in (first, second)],
                                 [(1.0, *a, 0.0), (1.0, *b, 0.0)])
                # The objects equal the no-LFE stream, renumbered by one.
                self.assertEqual(block.pcm[1::3].tobytes(), single.pcm[0::2].tobytes())
                self.assertEqual(block.pcm[2::3].tobytes(), single.pcm[1::2].tobytes())
                self.assertEqual([replace(u, signal_index=u.signal_index - 1) for u in (first, second)],
                                 list(single.object_updates))
        self.assertLess(max(abs(a - b) for a, b in zip((x for b in blocks for x in b.pcm[0::3]),
                                                       reference('zzzz'))), 2e-8)
        # The two outputs of the M/S element differ, so a swap is visible.
        self.assertNotEqual(blocks[0].pcm[1::3], blocks[0].pcm[2::3])

    def speakers(self, layout):
        with library.renderer(layout, sample_rate=48000) as renderer:
            return [s.name for s in renderer.speakers]

    def check_routes(self, blocks, rendered, layout):
        names = self.speakers(layout)
        self.assertEqual(len(names), SCENE_LAYOUTS[layout])
        self.assertEqual(names[:2], ['front_left', 'front_right'])
        lfe = names.index('lfe') if 'lfe' in names else None
        self.assertEqual(lfe, None if layout == '2.0' else 3)
        gain = 10 ** (-6 / 20)
        self.assertEqual([(r.start_sample, r.sample_count, len(r.planes)) for r in rendered],
                         [(b.start_sample, b.frames, len(names)) for b in blocks])
        for i, (block, out) in enumerate(zip(blocks, rendered)):
            # Signal 1 starts on the left, signal 2 on the right. AU 2 swaps them.
            left, right = (1, 2) if i < 2 else (2, 1)
            sends = {0: {left: 1.0}, 1: {right: 1.0}}
            if lfe is not None:
                sends[lfe] = {0: gain}
            for ch, plane in enumerate(out.planes):
                route = sends.get(ch, {})
                expected = [sum(block.pcm[3 * k + s] * g for s, g in route.items()) for k in range(block.frames)]
                worst = max(abs(x - y) for x, y in zip(plane, expected))
                self.assertLess(worst, 1e-8, f'{layout}: AU {i}, {names[ch]}')
                if not route:
                    self.assertFalse(any(plane), f'{layout}: AU {i}, {names[ch]} must stay silent')

    def test_render_layouts(self):
        if not library.can_render_adm_allocentric():
            self.skipTest('library without the allocentric scene renderer')
        blocks = self.decode(pair_scenario(), direct_lfe=True)
        plain = self.decode(pair_scenario(explicit=False))
        for layout in SCENE_LAYOUTS:
            with self.subTest(layout=layout):
                rendered = list(render_objects(library, blocks, layout=layout))
                self.check_routes(blocks, rendered, layout)
                # The LFE adds no route to a full-band speaker: those planes
                # equal the no-LFE stream's rendering bit for bit.
                without = list(render_objects(library, plain, layout=layout))
                names = self.speakers(layout)
                for out, ref in zip(rendered, without):
                    for name, a, b in zip(names, out.planes, ref.planes):
                        if name != 'lfe':
                            self.assertEqual(a.tobytes(), b.tobytes(), (layout, name))
                        else:
                            self.assertFalse(any(b))

    def test_lfe_gain_codes(self):
        # Table 101: codes below 15 give 15 - code dB, the others 14 - code.
        # The LFE plane follows signal 0's gain, the objects stay at 0 dB.
        if not library.can_render_adm_allocentric():
            self.skipTest('library without the allocentric scene renderer')
        for code, db in ((0, 15), (9, 6), (15, -1), (20, -6), (48, -34)):
            with self.subTest(code=code):
                block, = self.decode([frame(0, 2, oamd_bytes=oamd([LEFT, RIGHT], True, gain=code))], direct_lfe=True)
                self.assertAlmostEqual(block.object_updates[0].gain, 10 ** (db / 20), places=9)
                self.assertEqual([u.gain for u in block.object_updates[1:]], [1.0, 1.0])
                rendered, = render_objects(library, [block], layout='5.1')
                expected = [x * block.object_updates[0].gain for x in block.pcm[0::3]]
                self.assertLess(max(abs(a - b) for a, b in zip(rendered.planes[3], expected)), 1e-8)
                self.assertEqual(rendered.planes[0].tobytes(), array('f', block.pcm[1::3]).tobytes())

    def test_playback_switch(self):
        if not library.capabilities().get('ac4_playback'):
            self.skipTest('library without ac4_playback')
        units = [pair_programs(i, independent=PAIR_UNITS[i][2]) for i in range(4)]
        modes = {1: dict(direct_objects=True, bind_oamd=True, direct_lfe=True),
                 2: dict(direct_objects=True, bind_oamd=True)}
        # Without the option on ID 1, playback refuses that programme only.
        with library.ac4_playback({1: dict(direct_objects=True, bind_oamd=True), 2: modes[2]}) as playback:
            with self.assertRaises(ooa.Error) as failed:
                playback.push(units[0])
            self.assertEqual((failed.exception.status_name, failed.exception.diagnostic.get('presentation_id')),
                             ('unsupported', 1))
        wanted = (1, 2, 2, 1)
        with library.ac4_playback(modes) as playback:
            intervals = []
            for interval in playback.decode([b''.join(units)]):
                intervals.append(interval)
                if len(intervals) < len(wanted):
                    playback.select(wanted[len(intervals)])
        self.assertEqual([x.selected_id for x in intervals], list(wanted))
        tracked = {}
        for k, mode in modes.items():
            with library.ac4_reader(presentation_id=k, **mode) as reader:
                tracked[k] = list(reader.decode([b''.join(units)]))
        for k in modes:
            self.assertEqual([b for x in intervals for b in x.programs[k]], tracked[k])
        # ID 1 equals the single-programme stream with the LFE.
        self.assertEqual([b.pcm.tobytes() for b in tracked[1]],
                         [b.pcm.tobytes() for b in self.decode(pair_scenario(), direct_lfe=True)])
        self.assertEqual([b.object_updates for b in tracked[1]],
                         [b.object_updates for b in self.decode(pair_scenario(), direct_lfe=True)])
        if not library.can_render_adm_allocentric():
            return
        # The selected bus follows each programme's own renderer state.
        played = list(render_playback(library, intervals, layout='5.1'))
        alone = {k: list(render_objects(library, tracked[k], layout='5.1')) for k in modes}
        self.assertEqual([[p.tobytes() for p in out.planes] for out in played],
                         [[p.tobytes() for p in alone[k][i].planes] for i, k in enumerate(wanted)])
        self.assertTrue(any(played[0].planes[3]) and not any(played[1].planes[3]))
        self.check_routes(tracked[1], alone[1], '5.1')


if __name__ == '__main__':
    if len(sys.argv) > 2 and sys.argv[1] in ('cli', 'qmf'):
        TOOL = mp4.TOOL = sys.argv[2]
        test = ('DirectLfeCli', 'DirectLfeFragments.test_fragments_and_mp4_match_whole_frames') if sys.argv[1] == 'cli' \
            else ('DirectLfeQmf.test_qmf_signals',)
        unittest.main(argv=sys.argv[:1], defaultTest=test)
    elif len(sys.argv) > 3 and sys.argv[1] == 'host':
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(sys.argv[2])
        sys.path.insert(0, sys.argv[3])
        import ooa
        library = ooa.Library(sys.argv[2])
        from ooa.ac4_scene import render_objects, render_playback
        unittest.main(argv=sys.argv[:1], defaultTest=('DirectLfeHost', 'DirectLfeScene'))
    else:
        sys.exit('Expected cli STREAMS, qmf STREAMS or host LIBRARY PYTHON_DIR')

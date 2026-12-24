# SPDX-License-Identifier: Apache-2.0
"""Alignment, first differences, missing streams, failures and decoding starts of ACE traces."""
import contextlib
import copy
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import dts_ace_trace_diff as tool  # noqa: E402

# Stream sizes in bytes per AU, so offsets follow the access units.
SIZES = [900, 700, 800, 750, 820]


def stream_row(au, stream, *, offset, sync, masking='peak', bands=4):
    """A full-range row with the fields `ooa_streams decode dts-ace --ace-trace` writes."""
    base = 10 * au + stream
    return dict(au=au, offset=offset, sync=sync, stream=stream, channels=2 if stream else 1,
                coding_mode=0, active=2 if stream else 1, coded_bands=bands, intercept=4000 + base,
                unallocated=0, model=0, parameter=12, masking=masking,
                alloc=[base + b for b in range(bands)], refinement=[3] * bands, peak=[0] * bands,
                marks=[40, 60, 90, 600 + base, 604 + base],
                lognorm_0=[1.5 + b / 1024 for b in range(bands)],
                **({'lognorm_1': [2.25] * bands} if stream else {}))


def trace(units=range(5), streams=3, *, start=0, masking='peak', sync=lambda au: au in (0, 2)):
    rows = []
    for au in units:
        offset = sum(SIZES[start:au])
        for s in range(streams):
            rows.append(stream_row(au, s, offset=offset, sync=sync(au), masking=masking))
    return rows


def renumber(rows, first):
    """The trace of the same stream cut at AU `first`: AUs and offsets start from zero."""
    offset = next(r['offset'] for r in rows if r['au'] == first)
    out = []
    for r in rows:
        if r['au'] >= first:
            r = dict(copy.deepcopy(r), au=r['au'] - first, offset=r['offset'] - offset)
            out.append(r)
    return out


def failure(au, stream, bit, *, offset, error='invalid_ace_golomb_code'):
    return dict(au=au, offset=offset, sync=False, failed_stream=stream, failed_bit=bit, error=error)


class TraceDiff(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.count = 0

    def write(self, rows, raw=None):
        self.count += 1
        path = Path(self.folder.name) / f'{self.count}.jsonl'
        path.write_bytes(raw if raw is not None else b''.join(json.dumps(r).encode() + b'\n' for r in rows))
        return str(path)

    def run_tool(self, a, b, *options):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = tool.main([self.write(a), self.write(b), *options, '--json'])
        report = json.loads(out.getvalue()) if status != 2 else None
        return status, report, err.getvalue()

    def test_equal_traces(self):
        rows = trace()
        status, report, _ = self.run_tool(rows, copy.deepcopy(rows))
        self.assertEqual(status, 0)
        self.assertTrue(report['equal'])
        self.assertEqual((report['rows_compared'], report['rows_differing']), (15, 0))
        self.assertEqual(report['agree_from_au'], 0)
        self.assertIsNone(report['first_difference'])
        self.assertEqual(report['missing'], [])

    def test_settings_reported_once(self):
        # Two baselines, one per masking estimate, with otherwise equal rows.
        status, report, _ = self.run_tool(trace(), trace(masking='envelope'))
        self.assertEqual(status, 1)
        self.assertEqual(report['settings'], [dict(field='masking', a=['peak'], b=['envelope'])])
        self.assertIsNone(report['first_difference'])
        self.assertEqual(report['fields'], [])

    def test_optional_partition(self):
        # A trace can provide partition metadata without a masking estimate.
        a = trace()
        for r in a:
            del r['masking']
            r['partition'] = 'centered'
        _, report, _ = self.run_tool(a, trace())
        self.assertEqual(report['settings'], [dict(field='masking', a='<absent>', b=['peak']),
                                              dict(field='partition', a=['centered'], b='<absent>')])
        self.assertEqual(report['fields'], [])

    def test_first_band_and_order(self):
        a, b = trace(), trace()
        # AU 3 stream 0: the masking estimate of the top band moves the curve and band 2.
        row = next(r for r in b if (r['au'], r['stream']) == (3, 0))
        row['peak'][3] = 64
        row['intercept'] -= 34
        row['alloc'][2] -= 1
        row['marks'][3] += 2
        # A later stream has a lognorm difference in band 1.
        later = next(r for r in b if (r['au'], r['stream']) == (4, 2))
        later['lognorm_1'][1] += 0.25
        status, report, _ = self.run_tool(a, b)
        self.assertEqual(status, 1)
        first = report['first_difference']
        self.assertEqual((first['au'], first['stream']), (3, 0))
        self.assertEqual([(d['field'], d.get('band'), d.get('mark')) for d in first['fields']],
                         [('intercept', None, None), ('alloc', 2, None), ('peak', 3, None),
                          ('marks', None, 'spectrum end')])
        self.assertEqual([(d['a'], d['b']) for d in first['fields']], [(4030, 3996), (32, 31), (0, 64), (630, 632)])
        per_field = {e['field']: (e['first']['au'], e['first']['stream'], e['first'].get('band'), e['rows'])
                     for e in report['fields']}
        self.assertEqual(per_field, {'intercept': (3, 0, None, 1), 'alloc': (3, 0, 2, 1),
                                     'peak': (3, 0, 3, 1), 'marks': (3, 0, None, 1),
                                     'lognorm_1': (4, 2, 1, 1)})
        self.assertEqual(report['rows_differing'], 2)
        self.assertIsNone(report['agree_from_au'])

    def test_band_count_and_absent_fields(self):
        a, b = trace(), trace()
        row = next(r for r in b if (r['au'], r['stream']) == (1, 1))
        row['coded_bands'] = 5
        row['alloc'].append(99)
        # Coding mode 1 stops after the stream header.
        mode = next(r for r in b if (r['au'], r['stream']) == (2, 2))
        for key in list(mode):
            if key not in ('au', 'offset', 'sync', 'stream', 'channels'):
                del mode[key]
        mode['coding_mode'] = 1
        _, report, _ = self.run_tool(a, b)
        first = report['first_difference']
        self.assertEqual((first['au'], first['stream']), (1, 1))
        self.assertEqual(first['fields'][0], dict(field='coded_bands', a=4, b=5))
        self.assertEqual(first['fields'][1], dict(field='alloc', index=4, a='<absent>', b=99,
                                                  lengths=[4, 5], band=4))
        fields = {e['field']: e['first'] for e in report['fields']}
        self.assertEqual(fields['coding_mode'], dict(au=2, stream=2, a=0, b=1))
        self.assertEqual(fields['model'], dict(au=2, stream=2, a=0, b='<absent>'))

    def test_tolerance(self):
        a, b = trace(), trace()
        b[0]['lognorm_0'][0] += 1e-9
        self.assertEqual(self.run_tool(a, b)[0], 1)
        self.assertEqual(self.run_tool(a, b, '--tolerance', '1e-6')[0], 0)
        self.assertEqual(self.run_tool(a, b, '--ignore', 'lognorm_0')[0], 0)
        a[0]['lognorm_0'][0], b[0]['lognorm_0'][0] = 9, 10
        self.assertEqual(self.run_tool(a, b, '--tolerance', '1')[0], 0)
        b[0]['alloc'][0] += 1
        self.assertEqual(self.run_tool(a, b, '--tolerance', '1')[0], 1)

    def test_missing_stream(self):
        a, b = trace(), trace()
        b = [r for r in b if (r['au'], r['stream']) not in ((2, 2), (3, 2))]
        _, report, _ = self.run_tool(a, b)
        self.assertEqual(report['missing'], [dict(only_in='a', reason='missing', stream=2, aus='2-3', count=2)])
        self.assertIsNone(report['first_difference'])
        self.assertEqual(self.run_tool(a, b, '--streams', '0,1')[0], 0)

    def test_failure_and_rows_after_it(self):
        # A stops in stream 1 of AU 3. B reads to the end.
        full = trace()
        a = [r for r in full if (r['au'], r['stream']) < (3, 1)]
        a.append(failure(3, 1, 75, offset=sum(SIZES[:3])))
        status, report, _ = self.run_tool(a, full)
        self.assertEqual(status, 1)
        self.assertEqual(report['missing'], [
            dict(only_in='b', reason='after failure', stream=1, aus='3-4', count=2),
            dict(only_in='b', reason='after failure', stream=2, aus='3-4', count=2),
            dict(only_in='b', reason='after failure', stream=0, aus='4', count=1)])
        fail = report['failure']
        self.assertFalse(fail['same'])
        self.assertIsNone(fail['b'])
        self.assertEqual((fail['a']['au'], fail['a']['failed_stream'], fail['a']['failed_bit']), (3, 1, 75))
        # B read the same stream; bit 75 lies inside its first-pass refinement.
        self.assertEqual(fail['a']['other_segment'],
                         'between allocation end (60) and first refinement end (90)')

    def test_stream_filter_uses_original_au_range(self):
        a, b = trace(), trace(streams=1)
        status, report, _ = self.run_tool(a, b, '--streams', '2')
        self.assertEqual(status, 1)
        self.assertEqual(report['missing'], [dict(only_in='a', reason='missing', stream=2, aus='0-4', count=5)])
        self.assertIsNone(report['start'])
        self.assertEqual(report['rows_compared'], 0)
        self.assertEqual(self.run_tool(a, b, '--streams', '0')[0], 0)
        status, report, _ = self.run_tool(a, renumber(b, 2), '--streams', '0', '--shift', 'auto')
        self.assertEqual((status, report['shift'], report['rows_compared']), (1, 2, 3))
        self.assertIsNone(report['first_difference'])

    def test_stream_filter_preserves_failure_context(self):
        full = trace()
        stop = [r for r in full if (r['au'], r['stream']) < (4, 1)]
        stop.append(failure(4, 1, 75, offset=sum(SIZES[:4])))
        status, report, _ = self.run_tool(full, stop, '--streams', '0')
        self.assertEqual((status, report['failure']), (0, None))
        status, report, _ = self.run_tool(full, stop, '--streams', '2')
        self.assertEqual(status, 1)
        self.assertEqual(report['missing'], [dict(only_in='a', reason='after failure', stream=2, aus='4', count=1)])

    def test_failure_only_start_and_relative_offset(self):
        fail = dict(failure(0, 0, 8, offset=80), sync=True)
        status, report, _ = self.run_tool([fail], [dict(fail, offset=0)])
        self.assertEqual(status, 0)
        self.assertTrue(report['traces'][0]['first_sync'])
        self.assertEqual(report['traces'][0]['first_sync_au'], 0)
        status, report, _ = self.run_tool([fail], [dict(fail, sync=False)])
        self.assertEqual(status, 1)
        self.assertTrue(report['start']['a']['sync'])
        full = trace(range(3)) + [failure(3, 0, 8, offset=sum(SIZES[:3]))]
        cut = renumber(full, 2)
        _, report, _ = self.run_tool(full, cut, '--shift', '2')
        self.assertTrue(report['failure']['same'])
        cut[-1]['offset'] += 1
        _, report, _ = self.run_tool(full, cut, '--shift', '2')
        self.assertEqual(report['failure']['changed'], ['offset'])

    def test_first_common_au_anchors_offsets_even_with_missing_streams(self):
        a = trace(range(2), streams=1)
        b = trace(range(2), streams=1)
        b[0]['stream'] = 1
        b[1]['offset'] += 3
        _, report, _ = self.run_tool(a, b)
        self.assertEqual(report['first_difference']['fields'][0]['relative'], [900, 903])

    def test_ignore_settings_and_sync(self):
        a, b = trace(), trace(masking='envelope', sync=lambda au: au == 2)
        status, report, _ = self.run_tool(a, b, '--ignore', 'masking', '--ignore', 'sync')
        self.assertEqual((status, report['settings'], report['start']), (0, [], None))

    def test_lts_and_spare_bits(self):
        a = dict(trace()[0], lts_lag=200, lts_filter=24, lts_flag=1, lts_marks=[2, 9],
                 payload_bits=640, spare_nonzero=False)
        b = dict(a, lts_filter=0, lts_marks=[2, 14], spare_nonzero=True, alloc=[1, 1, 2, 3])
        _, report, _ = self.run_tool([a], [b])
        fields = report['first_difference']['fields']
        self.assertEqual([d['field'] for d in fields], ['lts_filter', 'alloc', 'lts_marks', 'spare_nonzero'])
        self.assertEqual(fields[2]['mark'], 'LTS end')
        off = {k: v for k, v in a.items() if k in ('au', 'offset', 'sync', 'stream', 'lts_marks')}
        _, report, _ = self.run_tool([failure(0, 0, 5, offset=0)], [dict(off, coding_mode=1)])
        self.assertEqual(report['failure']['a']['other_segment'], 'between LTS start (2) and LTS end (9)')

    def test_shorter_trace(self):
        # A cut input ends early without a failure row.
        status, report, _ = self.run_tool(trace(), trace(range(4)))
        self.assertEqual(status, 1)
        self.assertEqual(report['missing'], [dict(only_in='a', reason='after end', stream=s, aus='4', count=1)
                                             for s in range(3)])
        self.assertEqual([t['last_au'] for t in report['traces']], [4, 3])
        self.assertIsNone(report['failure'])

    def test_failure_moved(self):
        full = trace()
        a = [r for r in full if r['au'] < 4] + [failure(4, 0, 163, offset=sum(SIZES[:4]))]
        b = [r for r in full if r['au'] < 4] + [failure(4, 0, 157, offset=sum(SIZES[:4]))]
        status, report, _ = self.run_tool(a, b)
        self.assertEqual(status, 1)
        self.assertEqual(report['failure']['changed'], ['failed_bit'])
        self.assertEqual(report['missing'], [])
        self.assertEqual(self.run_tool(a, copy.deepcopy(a))[0], 0)

    def test_moved_start_and_shift(self):
        full = trace()
        # Decoding from sync AU 2 of the same file: preroll starts two AUs later.
        later = trace(range(2, 5), start=0)
        _, report, _ = self.run_tool(full, later)
        self.assertEqual(report['start'], dict(a=dict(au=0, sync=True), b=dict(au=2, sync=True)))
        self.assertEqual(report['missing'], [dict(only_in='a', reason='before start', stream=s, aus='0-1', count=2)
                                             for s in range(3)])
        self.assertIsNone(report['first_difference'])

        # A cut from AU 2, numbered from zero. Explicit and automatic shifts align it.
        cut = renumber(full, 2)
        for shift in ('2', 'auto'):
            status, report, _ = self.run_tool(full, cut, '--shift', shift)
            self.assertEqual(report['shift'], 2)
            self.assertEqual(report['traces'][1]['source_first_au'], 0)
            self.assertIsNone(report['first_difference'], shift)
            self.assertEqual(report['start']['b'], dict(au=2, sync=True))
        # Without a shift every row differs in the history it follows.
        _, report, _ = self.run_tool(full, cut)
        self.assertEqual(report['first_difference']['au'], 0)

    def test_history_converges(self):
        # The cut starts without the history of AU 0-1, so AU 2-3 differ, AU 4 agrees.
        full = trace()
        cut = renumber(full, 2)
        for r in cut:
            if r['au'] < 2:
                r['lognorm_0'][0] -= 0.5
        _, report, _ = self.run_tool(full, cut, '--shift', '2')
        self.assertEqual(report['first_difference']['source_au_b'], 0)
        self.assertEqual(report['agree_from_au'], 4)

    def test_failure_after_shift(self):
        full = trace()
        cut = [r for r in renumber(full, 2) if (r['au'], r['stream']) < (1, 2)]
        cut.append(failure(1, 2, 610, offset=SIZES[2]))
        _, report, _ = self.run_tool(full, cut, '--shift', 'auto')
        fail = report['failure']['b']
        self.assertEqual((fail['au'], fail['source_au'], fail['failed_stream']), (3, 1, 2))
        self.assertEqual(fail['other_segment'], 'between first refinement end (90) and spectrum end (632)')

    def test_auto_shift_needs_one_match(self):
        # Every sync AU has the same content, so the cut matches two of them.
        rows = trace()
        for r in rows:
            r.update(alloc=[1, 2, 3, 4], intercept=0, marks=[1, 2, 3, 4, 5])
        status, _, error = self.run_tool(rows, renumber(rows, 2), '--shift', 'auto')
        self.assertEqual(status, 2)
        self.assertIn('matches sync AUs 0, 2', error)
        status, _, error = self.run_tool(trace(), trace(sync=lambda au: False), '--shift', 'auto')
        self.assertEqual(status, 2)
        self.assertIn('no sync AU', error)

    def test_input_errors(self):
        good = self.write(trace())
        cases = {
            b'{"au": 0, "stream": 0}\nnot json\n': ':2: not a JSON object',
            b'{"au": 0, "stream": 0}\n{"au": 0, "stream": 0}\n': 'AU 0 stream 0 already traced',
            json.dumps(failure(0, 0, 1, offset=0)).encode() + b'\n{"au": 1, "stream": 0}\n':
                'row after the failure row',
            b'{"au": 0}\n': 'expected an integer "stream"',
            b'{"au": 0, "failed_stream": 0}\n': 'failure row without',
        }
        for raw, message in cases.items():
            err = io.StringIO()
            with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(tool.main([good, self.write(None, raw)]), 2)
            self.assertIn(message, err.getvalue())
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(tool.main([good, str(Path(self.folder.name) / 'none.jsonl')]), 2)

    def test_invalid_trace_metadata(self):
        row = trace()[0]
        fail = failure(0, 0, 1, offset=0)
        for bad in (dict(row, au=True), dict(row, stream=-1), dict(row, offset='0'), dict(row, masking=[]),
                    dict(row, marks=[1, 2, 3, 4, 5, 6]), dict(row, lts_marks=[1, None]),
                    dict(row, lognorm_0=[float('nan')]), dict(fail, failed_stream=[]),
                    dict(fail, failed_bit='0'), {k: v for k, v in fail.items() if k != 'offset'}):
            with self.subTest(row=bad):
                status, _, error = self.run_tool([row], [bad])
                self.assertEqual(status, 2)
                self.assertIn('.jsonl:1:', error)
        self.assertEqual(self.run_tool([], [row])[0], 2)
        self.assertEqual(self.run_tool([row, fail], [row])[0], 2)
        self.assertEqual(self.run_tool([row], [row, dict(row, stream=1, masking='envelope')])[0], 2)

    def test_invalid_options(self):
        for option in ('--tolerance=-1', '--tolerance=nan', '--tolerance=inf', '--limit=-1',
                       '--streams=', '--streams=-1', '--streams=99'):
            with self.subTest(option=option):
                self.assertEqual(self.run_tool(trace(), trace(), option)[0], 2)

    def test_text_report(self):
        full = trace()
        a = [r for r in full if (r['au'], r['stream']) < (3, 1)] + [failure(3, 1, 75, offset=sum(SIZES[:3]))]
        b = copy.deepcopy(full)
        b[4]['peak'][3] = 64
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            status = tool.main([self.write(a), self.write(b)])
        text = out.getvalue()
        self.assertEqual(status, 1)
        for line in ('First difference: AU 1 stream 1', '  peak band 3: 0 vs 64',
                     'only in B, after failure: stream 1 AU 3-4',
                     'A failure: AU 3 stream 1 bit 75, invalid_ace_golomb_code, offset 2400; '
                     'in B that bit lies between allocation end (60) and first refinement end (90)',
                     'B: no failure', 'Traces differ'):
            self.assertIn(line, text)


if __name__ == '__main__':
    unittest.main()

#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Locate the first differences between two `ooa_streams decode dts-ace --ace-trace` files.

Rows are aligned by access unit and full-range stream. Bands are compared in order,
so each difference names the first band that differs. The report lists, separately:

- the decoding start of each trace (the first AU, which begins preroll) and whether it moved;
- run settings that are constant within each trace (`masking`, optionally `partition`);
- the first row that differs and, for every field, where it first differs;
- streams that only one trace decoded inside the AUs both traces cover;
- the failure row of each trace, and where a failure bit lies in the other trace's marks.

Offsets are compared relative to each trace's offset at the first AU both cover, so a
trace of a stream cut from a sync AU lines up with the whole file. `--shift N` maps AU k
of the second trace to AU k + N of the first. `--shift auto` finds N from the first sync
AU of the second trace, whose rows must match exactly one sync AU of the first.

Exit status: 0 traces equal, 1 differences found, 2 usage or input error.
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import json
import math
from pathlib import Path
import sys
from typing import Any, Optional

# Key fields that identify a row. `offset` and `sync` are compared, `au` and `stream` align.
KEYS = ('au', 'stream')
# Constant for a run. Reported once, not per row.
SETTINGS = ('masking', 'partition')
# Per-stream scalars in the order the decoder fills them.
SCALARS = ('sync', 'offset', 'channels', 'coding_mode', 'lts_lag', 'lts_filter', 'lts_flag',
           'payload_bits', 'active', 'coded_bands', 'model', 'parameter', 'intercept', 'unallocated')
# Lists indexed by coded band.
BANDS = ('alloc', 'refinement', 'peak', 'lognorm_0', 'lognorm_1')
MARKS = {
    'lts_marks': ('LTS start', 'LTS end'),
    'marks': ('allocation start', 'allocation end', 'first refinement end', 'spectrum end',
              'late refinement end'),
}
FAILURE = ('failed_stream', 'failed_bit', 'error')


class TraceError(Exception):
    pass


@dataclass
class Trace:
    path: str
    rows: dict = field(default_factory=dict)       # (au, stream) -> row
    units: dict = field(default_factory=dict)      # au -> first row, including failures
    failure: Optional[dict] = None
    settings: dict = field(default_factory=dict)   # name -> constant run setting

    def sync_rows(self, streams):
        grouped = {}
        for (au, stream), row in self.rows.items():
            if row.get('sync') and (streams is None or stream in streams):
                grouped.setdefault(au, {})[stream] = row
        return grouped


def unsigned(value):
    return type(value) is int and value >= 0


def finite_float(value):
    number = float(value)
    if not math.isfinite(number):
        raise ValueError(f'non-finite number {value}')
    return number


def load(path: str) -> Trace:
    trace = Trace(path)
    try:
        with Path(path).open('rb') as lines:
            for number, line in enumerate(lines, 1):
                if not line.strip():
                    continue
                where = f'{path}:{number}'
                try:
                    row = json.loads(line, parse_float=finite_float, parse_constant=finite_float)
                except (ValueError, RecursionError) as error:
                    raise TraceError(f'{where}: not a JSON object ({error})') from error
                add_row(trace, row, where)
    except OSError as error:
        raise TraceError(f'{path}: {error.strerror}') from error
    if not trace.units:
        raise TraceError(f'{path}:1: empty ACE trace')
    return trace


def add_row(trace, row, where):
    if not isinstance(row, dict) or not unsigned(row.get('au')):
        raise TraceError(f'{where}: expected a non-negative integer "au"')
    if trace.failure is not None:
        raise TraceError(f'{where}: row after the failure row')
    if 'offset' in row and not unsigned(row['offset']):
        raise TraceError(f'{where}: expected a non-negative integer "offset"')
    if 'sync' in row and not isinstance(row['sync'], bool):
        raise TraceError(f'{where}: expected a boolean "sync"')
    trace.units.setdefault(row['au'], row)
    for name, labels in MARKS.items():
        if name in row:
            marks = row[name]
            if (not isinstance(marks, list) or len(marks) != len(labels)
                    or not all(map(unsigned, marks)) or marks != sorted(marks)):
                raise TraceError(f'{where}: expected {len(labels)} ordered bit positions in "{name}"')
    if 'failed_stream' in row:
        if any(k not in row for k in (*FAILURE, 'offset')):
            raise TraceError(f'{where}: failure row without {", ".join(FAILURE)}, offset')
        if (not unsigned(row['failed_stream']) or not unsigned(row['failed_bit'])
                or not isinstance(row['error'], str) or 'stream' in row):
            raise TraceError(f'{where}: invalid failure row')
    elif not unsigned(row.get('stream')):
        raise TraceError(f'{where}: expected an integer "stream" >= 0 or a failure row')
    key = row['au'], row.get('stream', row.get('failed_stream'))
    if key in trace.rows:
        raise TraceError(f'{where}: AU {key[0]} stream {key[1]} already traced')
    if 'failed_stream' in row:
        trace.failure = row
        return
    trace.rows[key] = row
    for name in SETTINGS:
        if name in row:
            value = row[name]
            if not isinstance(value, str) or trace.settings.setdefault(name, value) != value:
                raise TraceError(f'{where}: expected a constant string for "{name}"')


def equal(name, a, b, tolerance) -> bool:
    if isinstance(a, bool) or isinstance(b, bool):
        return a is b
    if tolerance and isinstance(a, (int, float)) and isinstance(b, (int, float)):
        # The stream writer also emits whole-valued floating-point norms as JSON integers.
        if isinstance(a, int) and isinstance(b, int):
            return abs(a - b) <= tolerance if name in ('lognorm_0', 'lognorm_1') else a == b
        return math.isclose(a, b, rel_tol=0, abs_tol=tolerance)
    return a == b


ABSENT = '<absent>'


def compare_value(name, a, b, tolerance):
    """None when equal, else a dict describing the first difference of one field."""
    if a is ABSENT or b is ABSENT:
        return dict(field=name, a=a, b=b)
    if isinstance(a, list) and isinstance(b, list):
        for i in range(max(len(a), len(b))):
            x = a[i] if i < len(a) else ABSENT
            y = b[i] if i < len(b) else ABSENT
            if x is ABSENT or y is ABSENT or not equal(name, x, y, tolerance):
                d = dict(field=name, index=i, a=x, b=y)
                if len(a) != len(b):
                    d['lengths'] = [len(a), len(b)]
                if name in BANDS:
                    d['band'] = i
                elif name in MARKS:
                    d['mark'] = MARKS[name][i]
                return d
        return None
    return None if equal(name, a, b, tolerance) else dict(field=name, a=a, b=b)


def rank(name):
    if name in SCALARS:
        return 0, SCALARS.index(name)
    if name in BANDS:
        return 1, BANDS.index(name)
    if name in MARKS:
        return 2, tuple(MARKS).index(name)
    return 3, name


def compare_rows(a, b, base, tolerance, ignore):
    names = (set(a) | set(b)) - set(KEYS) - set(SETTINGS) - ignore
    found = []
    for name in sorted(names, key=rank):
        x, y = a.get(name, ABSENT), b.get(name, ABSENT)
        if name == 'offset' and isinstance(x, int) and isinstance(y, int):
            x, y = x - base[0], y - base[1]
        d = compare_value(name, x, y, tolerance)
        if d:
            if name == 'offset':
                d.update(a=a.get('offset', ABSENT), b=b.get('offset', ABSENT), relative=[x, y])
            found.append(d)
    # Header fields first, then by first differing band, then marks and the rest.
    return sorted(found, key=lambda d: (0, rank(d['field'])) if d['field'] in SCALARS
                  else (1, d.get('band', math.inf), rank(d['field'])))


def ranges(values):
    """[1, 2, 3, 7] -> '1-3, 7'."""
    out, values = [], sorted(values)
    for v in values:
        if out and v == out[-1][1] + 1:
            out[-1][1] = v
        else:
            out.append([v, v])
    return ', '.join(str(a) if a == b else f'{a}-{b}' for a, b in out)


def mark_segment(row, bit):
    """Locate a failed read in the other trace, including LTS-only streams."""
    points = [(pos, label) for name, labels in MARKS.items() for pos, label in zip(row.get(name, ()), labels)]
    if not points:
        return None
    if bit < points[0][0]:
        return f'before {points[0][1]}'
    for (left, start), (right, end) in zip(points, points[1:]):
        if bit < right:
            return f'between {start} ({left}) and {end} ({right})'
    return f'after {points[-1][1]} ({points[-1][0]})'


def auto_shift(a: Trace, b: Trace, tolerance, ignore, streams=None) -> int:
    sync_b = b.sync_rows(streams)
    if not sync_b:
        raise TraceError(f'{b.path}: no sync AU to align with --shift auto')
    start = min(sync_b)
    target = sync_b[start]
    matches = []
    for au, rows in a.sync_rows(streams).items():
        if rows.keys() == target.keys() and all(
                not compare_rows(row, target[s], (0, 0), tolerance, ignore | {'offset'})
                for s, row in rows.items()):
            matches.append(au)
    if len(matches) != 1:
        found = f'sync AUs {ranges(matches)}' if matches else 'no sync AU'
        raise TraceError(f'--shift auto: sync AU {start} of {b.path} matches {found} of {a.path}')
    return matches[0] - start


def diff(a: Trace, b: Trace, shift=0, tolerance=0.0, ignore=frozenset(), streams=None):
    """Compare two loaded traces. Returns a JSON-serialisable report."""
    rows_a = a.rows if streams is None else {k: v for k, v in a.rows.items() if k[1] in streams}
    rows_b = {(au + shift, s): v for (au, s), v in b.rows.items() if streams is None or s in streams}
    fail_a = a.failure
    fail_b = dict(b.failure, au=b.failure['au'] + shift) if b.failure else None
    # Filtering streams must preserve the original AU coverage, including failures.
    units_a = a.units
    units_b = {au + shift: row for au, row in b.units.items()}

    report: dict[str, Any] = dict(a=a.path, b=b.path, shift=shift, equal=True)

    def describe(units, trace, rows, delta):
        first = min(units)
        row = units[first]
        sync = min((au for au, r in units.items() if r.get('sync')), default=None)
        return dict(rows=len(rows), first_au=first, last_au=max(units),
                    first_offset=row.get('offset'), first_sync=bool(row.get('sync')), first_sync_au=sync,
                    settings={k: [v] for k, v in trace.settings.items()}, source_first_au=first - delta)

    ta = describe(units_a, a, rows_a, 0)
    tb = describe(units_b, b, rows_b, shift)
    report['traces'] = [ta, tb]
    settings = [dict(field=name, a=ta['settings'].get(name, ABSENT), b=tb['settings'].get(name, ABSENT))
                for name in SETTINGS if name not in ignore and a.settings.get(name) != b.settings.get(name)]
    report['settings'] = settings

    # Decoding start. Preroll begins at the first traced AU.
    start = None
    if ta['first_au'] != tb['first_au'] or ('sync' not in ignore and ta['first_sync'] != tb['first_sync']):
        start = dict(a=dict(au=ta['first_au'], sync=ta['first_sync']),
                     b=dict(au=tb['first_au'], sync=tb['first_sync']))
    report['start'] = start

    # AUs both traces cover. Rows before the later start or after the earlier end are
    # attributed to the start, the failure or the end of a trace, not to missing streams.
    lo = max(ta['first_au'], tb['first_au'])
    hi = min(ta['last_au'], tb['last_au'])
    common = sorted(rows_a.keys() & rows_b.keys())
    anchor = min(units_a.keys() & units_b.keys(), default=None)
    base = (units_a[anchor].get('offset', 0), units_b[anchor].get('offset', 0)) if anchor is not None else (0, 0)
    report['overlap'] = dict(first_au=lo, last_au=hi) if lo <= hi else None
    report['compared_aus'] = [common[0][0], common[-1][0]] if common else None

    # Streams only one trace decoded.
    groups = {}
    for au, s in rows_a.keys() ^ rows_b.keys():
        side = 'a' if (au, s) in rows_a else 'b'
        other, failure = (tb, fail_b) if side == 'a' else (ta, fail_a)
        if au < other['first_au']:
            reason = 'before start'
        elif failure and (au, s) >= (failure['au'], failure['failed_stream']):
            reason = 'after failure'
        elif au > other['last_au']:
            reason = 'after end'
        else:
            reason = 'missing'
        groups.setdefault((side, reason, s), []).append(au)
    report['missing'] = [dict(only_in=k[0], reason=k[1], stream=k[2], aus=ranges(v), count=len(v))
                         for k, v in sorted(groups.items(), key=lambda kv: (min(kv[1]), kv[0]))]

    # Field differences on aligned rows.
    first = None
    fields: dict[str, dict] = {}
    last_difference = None
    differing = 0
    for key in common:
        found = compare_rows(rows_a[key], rows_b[key], base, tolerance, ignore)
        if not found:
            continue
        differing += 1
        last_difference = key[0]
        if first is None:
            first = dict(au=key[0], stream=key[1], source_au_b=key[0] - shift, fields=found)
        for d in found:
            entry = fields.setdefault(d['field'], dict(field=d['field'], rows=0, first=None, last_au=None))
            entry['rows'] += 1
            entry['last_au'] = key[0]
            if entry['first'] is None:
                entry['first'] = dict(au=key[0], stream=key[1], **{k: v for k, v in d.items() if k != 'field'})
    report['first_difference'] = first
    report['fields'] = sorted(fields.values(), key=lambda e: (e['first']['au'], e['first']['stream'],
                                                             e['first'].get('band', math.inf), rank(e['field'])))
    report['rows_compared'] = len(common)
    report['rows_differing'] = differing
    # The first AU from which every aligned row agrees to the end of the overlap.
    report['agree_from_au'] = next((au for au, _ in common if last_difference is None or au > last_difference), None)

    # An unselected failure still explains later missing rows, but is not compared.
    if streams is not None:
        if fail_a and fail_a['failed_stream'] not in streams:
            fail_a = None
        if fail_b and fail_b['failed_stream'] not in streams:
            fail_b = None
        if not (rows_a or rows_b or fail_a or fail_b):
            raise TraceError('--streams: no selected stream in either trace')
    failure = None
    if fail_a or fail_b:
        def place(f, own, other_rows):
            if not f:
                return None
            d = dict(f)
            d['source_au'] = f['au'] - (0 if own == 'a' else shift)
            other = other_rows.get((f['au'], f['failed_stream']))
            if other is not None:
                d['other_marks'] = other.get('marks')
                if 'lts_marks' in other:
                    d['other_lts_marks'] = other['lts_marks']
                d['other_segment'] = mark_segment(other, f['failed_bit'])
            return d
        failure = dict(a=place(fail_a, 'a', rows_b), b=place(fail_b, 'b', rows_a))
        if fail_a and fail_b:
            changed = (['au'] if fail_a['au'] != fail_b['au'] else [])
            changed.extend(d['field'] for d in compare_rows(fail_a, fail_b, base, tolerance, ignore))
            failure['changed'] = changed
            failure['same'] = not changed
        else:
            failure['same'] = False
    report['failure'] = failure

    report['equal'] = not (settings or start or report['missing'] or first
                           or (failure and not failure['same'])
                           or (report['traces'][0].get('last_au') != report['traces'][1].get('last_au')))
    return report


def show(value):
    return json.dumps(value) if value is not ABSENT else value


def describe_difference(d):
    where = ''
    if 'band' in d:
        where = f' band {d["band"]}'
    elif 'mark' in d:
        where = f'[{d["index"]}] ({d["mark"]})'
    elif 'index' in d:
        where = f' [{d["index"]}]'
    text = f'{d.get("field", "")}{where}: {show(d["a"])} vs {show(d["b"])}'
    if 'lengths' in d:
        text += f' (lengths {d["lengths"][0]} vs {d["lengths"][1]})'
    if 'relative' in d:
        text += f' (relative {d["relative"][0]} vs {d["relative"][1]})'
    return text


def print_report(r, out=None, limit=20):
    out = out or sys.stdout
    p = lambda *s: print(*s, file=out)  # noqa: E731
    ta, tb = r['traces']
    p(f'A: {r["a"]}')
    p(f'B: {r["b"]}' + (f' (AU k of B aligned to AU k{r["shift"]:+d} of A)' if r['shift'] else ''))
    for name, t in (('A', ta), ('B', tb)):
        settings = ', '.join(f'{k} {"/".join(v)}' for k, v in t['settings'].items()) or 'no run settings'
        p(f'{name}: {t["rows"]} rows, AU {t["first_au"]}-{t["last_au"]}, decoding starts at AU {t["first_au"]}'
          f' ({"sync" if t["first_sync"] else "not sync"}, offset {t["first_offset"]}), {settings}')
    for s in r['settings']:
        p(f'Setting {s["field"]}: {"/".join(s["a"]) if s["a"] is not ABSENT else ABSENT} vs '
          f'{"/".join(s["b"]) if s["b"] is not ABSENT else ABSENT}')
    if r['start']:
        a, b = r['start']['a'], r['start']['b']
        p(f'Decoding start (preroll start) moved: A AU {a["au"]} {"sync" if a["sync"] else "not sync"}, '
          f'B AU {b["au"]} {"sync" if b["sync"] else "not sync"}')
    if ta.get('last_au') != tb.get('last_au'):
        p(f'Last AU: A {ta.get("last_au")}, B {tb.get("last_au")}')
    if r['compared_aus']:
        p(f'Compared {r["rows_compared"]} rows in AU {r["compared_aus"][0]}-{r["compared_aus"][1]}, '
          f'{r["rows_differing"]} differ')
    f = r['first_difference']
    if f:
        source = f' (B AU {f["source_au_b"]})' if r['shift'] else ''
        p(f'First difference: AU {f["au"]}{source} stream {f["stream"]}')
        for d in f['fields']:
            p(f'  {describe_difference(d)}')
        if r['agree_from_au'] is not None:
            p(f'Rows agree again from AU {r["agree_from_au"]} to the end of the overlap')
    elif r['compared_aus']:
        p('Aligned rows: no field differences')
    if r['fields']:
        p('First difference per field:')
        for e in r['fields']:
            first = dict(e['first'], field=e['field'])
            p(f'  AU {first["au"]} stream {first["stream"]} {describe_difference(first)}'
              f' ({e["rows"]} row{"s" if e["rows"] != 1 else ""}, last AU {e["last_au"]})')
    if r['missing']:
        p('Streams only in one trace:')
        for m in r['missing'][:limit]:
            p(f'  only in {m["only_in"].upper()}, {m["reason"]}: stream {m["stream"]} AU {m["aus"]}')
        if len(r['missing']) > limit:
            p(f'  ... {len(r["missing"]) - limit} more groups')
    if r['failure']:
        for name in ('a', 'b'):
            d = r['failure'][name]
            if not d:
                p(f'{name.upper()}: no failure')
                continue
            source = f' (B AU {d["source_au"]})' if name == 'b' and r['shift'] else ''
            line = (f'{name.upper()} failure: AU {d["au"]}{source} stream {d["failed_stream"]} '
                    f'bit {d["failed_bit"]}, {d["error"]}, offset {d["offset"]}')
            if d.get('other_segment'):
                line += f'; in {"B" if name == "a" else "A"} that bit lies {d["other_segment"]}'
            if 'sync' in d:
                line += ' (sync AU)' if d['sync'] else ' (non-sync AU)'
            p(line)
        if r['failure'].get('changed'):
            p(f'Failure changed: {", ".join(r["failure"]["changed"])}')
        elif r['failure']['same']:
            p('Failure: all compared fields agree')
    p('Traces are equal' if r['equal'] else 'Traces differ')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('a', help='first --ace-trace JSON Lines file')
    parser.add_argument('b', help='second --ace-trace JSON Lines file')
    parser.add_argument('--shift', default='0',
                        help='AU k of B is AU k+N of A, or "auto" to align on the first sync AU of B')
    parser.add_argument('--tolerance', type=float, default=0.0,
                        help='absolute tolerance for non-integer values such as lognorm (default exact)')
    parser.add_argument('--ignore', action='append', default=[], metavar='FIELD',
                        help='field to leave out of the comparison (repeatable)')
    parser.add_argument('--streams', help='comma-separated full-range stream indices to compare')
    parser.add_argument('--limit', type=int, default=20, help='groups of missing streams to print')
    parser.add_argument('--json', action='store_true', help='print the report as JSON')
    args = parser.parse_args(argv)
    try:
        if not math.isfinite(args.tolerance) or args.tolerance < 0:
            raise TraceError('--tolerance: expected a finite non-negative number')
        if args.limit < 0:
            raise TraceError('--limit: expected a non-negative integer')
        ignore = frozenset(args.ignore)
        streams = None
        if args.streams is not None:
            try:
                streams = {int(s) for s in args.streams.split(',')}
                if min(streams) < 0:
                    raise ValueError
            except ValueError:
                raise TraceError(f'--streams: expected non-negative integers, got {args.streams!r}') from None
        a, b = load(args.a), load(args.b)
        if args.shift == 'auto':
            shift = auto_shift(a, b, args.tolerance, ignore, streams)
        else:
            try:
                shift = int(args.shift)
            except ValueError:
                raise TraceError(f'--shift: expected an integer or "auto", got {args.shift!r}') from None
        report = diff(a, b, shift, args.tolerance, ignore, streams)
    except TraceError as error:
        print(f'error: {error}', file=sys.stderr)
        return 2
    if args.json:
        json.dump(report, sys.stdout, indent=1, default=str)
        print()
    else:
        print_report(report, limit=args.limit)
    return 0 if report['equal'] else 1


if __name__ == '__main__':
    sys.exit(main())

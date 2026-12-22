#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Locate the first differences between two `ooa_streams decode dts-ace --ace-trace` files.

Rows are aligned by access unit and full-range stream. Bands are compared in order,
so each difference names the first band that differs. The report lists, separately:

- the decoding start of each trace (the first AU, which begins preroll) and whether it moved;
- run settings that are constant within each trace (`masking`, the older `partition`);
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
SCALARS = ('sync', 'offset', 'channels', 'coding_mode', 'active', 'coded_bands', 'model',
           'parameter', 'intercept', 'unallocated')
# Lists indexed by coded band.
BANDS = ('alloc', 'refinement', 'peak', 'lognorm_0', 'lognorm_1')
MARKS = ('allocation start', 'allocation end', 'first refinement end', 'spectrum end',
         'late refinement end')
FAILURE = ('failed_stream', 'failed_bit', 'error')


class TraceError(Exception):
    pass


@dataclass
class Trace:
    path: str
    rows: dict = field(default_factory=dict)       # (au, stream) -> row
    failure: Optional[dict] = None
    settings: dict = field(default_factory=dict)   # name -> set of values

    def first_sync(self) -> Optional[int]:
        return next((au for au, _ in sorted(self.rows) if self.rows[au, _].get('sync')), None)

    def streams(self, au) -> list:
        return sorted(s for a, s in self.rows if a == au)


def load(path: str) -> Trace:
    trace = Trace(path)
    try:
        lines = Path(path).read_bytes().splitlines()
    except OSError as error:
        raise TraceError(f'{path}: {error.strerror}') from error
    for number, line in enumerate(lines, 1):
        where = f'{path}:{number}'
        if not line.strip():
            continue
        try:
            row = json.loads(line)
        except (ValueError, UnicodeDecodeError) as error:
            raise TraceError(f'{where}: not a JSON object ({error})') from error
        if not isinstance(row, dict) or not isinstance(row.get('au'), int):
            raise TraceError(f'{where}: expected an object with an integer "au"')
        if trace.failure is not None:
            raise TraceError(f'{where}: row after the failure row')
        if 'failed_stream' in row:
            if any(k not in row for k in FAILURE):
                raise TraceError(f'{where}: failure row without {", ".join(FAILURE)}')
            trace.failure = row
            continue
        if not isinstance(row.get('stream'), int):
            raise TraceError(f'{where}: expected an integer "stream" or a failure row')
        key = row['au'], row['stream']
        if key in trace.rows:
            raise TraceError(f'{where}: AU {key[0]} stream {key[1]} already traced')
        trace.rows[key] = row
        for name in SETTINGS:
            if name in row:
                trace.settings.setdefault(name, set()).add(row[name])
    return trace


def equal(a, b, tolerance) -> bool:
    if isinstance(a, bool) or isinstance(b, bool):
        return a is b
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        if isinstance(a, int) and isinstance(b, int):
            return a == b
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
            if x is ABSENT or y is ABSENT or not equal(x, y, tolerance):
                d = dict(field=name, index=i, a=x, b=y)
                if len(a) != len(b):
                    d['lengths'] = [len(a), len(b)]
                if name in BANDS:
                    d['band'] = i
                elif name == 'marks' and i < len(MARKS):
                    d['mark'] = MARKS[i]
                return d
        return None
    return None if equal(a, b, tolerance) else dict(field=name, a=a, b=b)


def rank(name):
    if name in SCALARS:
        return 0, SCALARS.index(name)
    if name in BANDS:
        return 1, BANDS.index(name)
    if name == 'marks':
        return 2, 0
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


def mark_segment(marks, bit):
    """Which part of a stream's syntax a stream-relative bit falls in, by the trace marks."""
    if not isinstance(marks, list) or not marks:
        return None
    if bit < marks[0]:
        return 'before allocation start'
    for i in range(1, len(marks)):
        if bit < marks[i]:
            return f'between {MARKS[i - 1]} ({marks[i - 1]}) and {MARKS[i]} ({marks[i]})'
    return f'after {MARKS[min(len(marks), len(MARKS)) - 1]} ({marks[-1]})'


def auto_shift(a: Trace, b: Trace, tolerance, ignore) -> int:
    start = b.first_sync()
    if start is None:
        raise TraceError(f'{b.path}: no sync AU to align with --shift auto')
    streams = b.streams(start)
    matches = []
    for au in sorted({au for au, _ in a.rows}):
        if a.streams(au) != streams or not a.rows[au, streams[0]].get('sync'):
            continue
        rows = [(a.rows[au, s], b.rows[start, s]) for s in streams]
        if all(not compare_rows(x, y, (x['offset'], y['offset']), tolerance, ignore | {'offset'})
               for x, y in rows):
            matches.append(au)
    if len(matches) != 1:
        found = f'sync AUs {ranges(matches)}' if matches else 'no sync AU'
        raise TraceError(f'--shift auto: sync AU {start} of {b.path} matches {found} of {a.path}')
    return matches[0] - start


def diff(a: Trace, b: Trace, shift=0, tolerance=0.0, ignore=frozenset(), streams=None):
    """Compare two loaded traces. Returns a JSON-serialisable report."""
    def keep(key):
        return streams is None or key[1] in streams

    rows_a = {k: v for k, v in a.rows.items() if keep(k)}
    rows_b = {(au + shift, s): v for (au, s), v in b.rows.items() if keep((au, s))}
    fail_a = a.failure
    fail_b = dict(b.failure, au=b.failure['au'] + shift) if b.failure else None
    units_a = sorted({au for au, _ in rows_a} | ({fail_a['au']} if fail_a else set()))
    units_b = sorted({au for au, _ in rows_b} | ({fail_b['au']} if fail_b else set()))

    report: dict[str, Any] = dict(a=a.path, b=b.path, shift=shift, equal=True)

    def describe(units, trace, rows, failure, delta):
        if not units:
            return dict(rows=0)
        first = units[0]
        row = next((rows[k] for k in sorted(rows) if k[0] == first), None)
        sync = next((au for au, s in sorted(rows) if rows[au, s].get('sync')), None)
        return dict(rows=len(rows), first_au=first, last_au=units[-1],
                    first_offset=row.get('offset') if row else (failure or {}).get('offset'),
                    first_sync=bool(row and row.get('sync')), first_sync_au=sync,
                    settings={k: sorted(map(str, v)) for k, v in sorted(trace.settings.items())},
                    source_first_au=first - delta)

    report['traces'] = [describe(units_a, a, rows_a, fail_a, 0), describe(units_b, b, rows_b, fail_b, shift)]

    # Run settings.
    settings = []
    for name in sorted(set(a.settings) | set(b.settings)):
        x, y = a.settings.get(name), b.settings.get(name)
        if x != y:
            settings.append(dict(field=name, a=sorted(map(str, x)) if x else ABSENT,
                                 b=sorted(map(str, y)) if y else ABSENT))
    report['settings'] = settings

    # Decoding start. Preroll begins at the first traced AU.
    start = None
    if units_a and units_b:
        ta, tb = report['traces']
        if (ta['first_au'], ta['first_sync']) != (tb['first_au'], tb['first_sync']):
            start = dict(a=dict(au=ta['first_au'], sync=ta['first_sync']),
                         b=dict(au=tb['first_au'], sync=tb['first_sync']))
    report['start'] = start

    # AUs both traces cover. Rows before the later start or after the earlier end are
    # attributed to the start, the failure or the end of a trace, not to missing streams.
    lo = max(units_a[0], units_b[0]) if units_a and units_b else 0
    hi = min(units_a[-1], units_b[-1]) if units_a and units_b else -1
    common = sorted(k for k in set(rows_a) & set(rows_b) if lo <= k[0] <= hi)
    base = (rows_a[common[0]].get('offset', 0), rows_b[common[0]].get('offset', 0)) if common else (0, 0)
    report['overlap'] = dict(first_au=lo, last_au=hi) if lo <= hi else None
    report['compared_aus'] = [common[0][0], common[-1][0]] if common else None

    # Streams only one trace decoded.
    def outside(units, failure, au):
        if au < units[0]:
            return 'before start'
        if failure and au >= failure['au']:
            return 'after failure'
        return 'after end'

    missing = []
    for key in sorted(set(rows_a) ^ set(rows_b)):
        au, s = key
        side = 'a' if key in rows_a else 'b'
        other_units, other_fail = (units_b, fail_b) if side == 'a' else (units_a, fail_a)
        if lo <= au <= hi and not (other_fail and au == other_fail['au'] and s >= other_fail['failed_stream']):
            reason = 'missing'
        elif lo <= au <= hi:
            reason = 'after failure'
        else:
            reason = outside(other_units, other_fail, au)
        missing.append(dict(au=au, stream=s, only_in=side, reason=reason))
    groups = {}
    for m in missing:
        groups.setdefault((m['only_in'], m['reason'], m['stream']), []).append(m['au'])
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
    later = [au for au, _ in common if last_difference is not None and au > last_difference]
    report['agree_from_au'] = None if not common else (lo if last_difference is None else
                                                       (min(later) if later else None))

    # Failures.
    failure = None
    if fail_a or fail_b:
        def place(f, own, other_rows):
            if not f:
                return None
            d = {k: f[k] for k in ('au', 'offset', 'failed_stream', 'failed_bit', 'error')}
            d['source_au'] = f['au'] - (0 if own == 'a' else shift)
            other = other_rows.get((f['au'], f['failed_stream']))
            if other is not None:
                d['other_marks'] = other.get('marks')
                d['other_segment'] = mark_segment(other.get('marks'), f['failed_bit'])
            return d
        failure = dict(a=place(fail_a, 'a', rows_b), b=place(fail_b, 'b', rows_a))
        if fail_a and fail_b:
            changed = [k for k in ('au', 'failed_stream', 'failed_bit', 'error') if fail_a[k] != fail_b[k]]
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
        if not t['rows']:
            p(f'{name}: no stream rows')
            continue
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
            p(line)
        if r['failure'].get('changed'):
            p(f'Failure changed: {", ".join(r["failure"]["changed"])}')
        elif r['failure']['same']:
            p('Failure: same AU, stream, bit and error')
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
        a, b = load(args.a), load(args.b)
        ignore = frozenset(args.ignore)
        streams = None
        if args.streams:
            try:
                streams = {int(s) for s in args.streams.split(',')}
            except ValueError:
                raise TraceError(f'--streams: expected integers, got {args.streams!r}') from None
        if args.shift == 'auto':
            shift = auto_shift(a, b, args.tolerance, ignore)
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

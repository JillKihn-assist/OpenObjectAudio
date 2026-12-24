#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Locate where MPEG-H HOA spatial-prediction history differs between OOA,
the fixed libmpegh spatial layer and an independent formula.

Twelve authored sequences exercise the prediction endpoints. In the detailed
comparison (switched in tests/fixtures/mpegh_spatial_prediction.py), AU 0
holds direction 1 with a prediction, AU 1 holds only a scalar vector and
therefore no HOAPredictionInfo, and AU 2 returns to direction 900 with
PSPredictionActive = 0. The same HOAConfig, HOAFrame bits and transport PCM
drive libmpegh twice. "original" reuses the parsed frame structure as the
libmpegh decoder does. "reset" only clears ps_prediction_active before each
HOAFrame is read. The independent formula is evaluated twice as well, once
with the history that OOA documents and once with the endpoint that the
reused flag implies. All five ACN/N3D fields are rendered to CICP 19 with
the libmpegh HOA renderer for the speaker comparison.

The three sequences in HOLES carry zero source entries before nonzero ones.
The pinned reference cannot parse them (see HOLES), so the script only
requires that OOA matches the formula there and that the pinned reference
differs.

The three sequences in SIGNED carry PredGains codes whose top bit is set.
OOA reads a code as a b-bit two's complement integer q and the pinned
reference as an unsigned one. The script requires that OOA matches the
formula with the signed gains and that the pinned reference matches the same
formula with the unsigned gains, in ACN/N3D and after CICP 19 rendering.

The script needs a libmpegh f7ff0ac checkout, which stays outside the
repository together with its tables. The direction table is the caller's
900.txt. Nothing is written into the source tree.
"""
import argparse
import json
from pathlib import Path
import struct
import subprocess
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
from fixtures.mpegh_fd import N  # noqa: E402
from fixtures.mpegh_spatial_prediction import (  # noqa: E402
    cancelled, extremes, handoff, maximum, multiple, predicted, regrouped, reused, summed, switched,
    unsigned_gain)
from mpegh_directions import read_nodes  # noqa: E402
from mpegh_spatial_prediction import resumed  # noqa: E402

LIBMPEGH = 'f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8'
DRIVER = ROOT / 'tools/mpegh_hoa_spatial_reference.c'
# Float32 arithmetic in libmpegh and the 1.6e-6 idealized coarse grid of the
# fixture bound the agreement of matching histories.
FLOOR = 1e-6
# Zero PredDirSigIds entries before a nonzero one. The pinned reference reads
# gain words only for nonzero entries among the first G entries and stops each
# target's sum at its first zero, so these cases are expected to differ.
HOLES = ('regrouped', 'reused_ambient', 'reused_empty')
# PredGains codes with the top bit set. Each fixture also builds the formula
# with the unsigned reading of the same codes.
SIGNED = {'extremes': extremes, 'cancelled': cancelled, 'summed': summed}


def build_driver(checkout, build):
    head = subprocess.run(['git', '-C', str(checkout), 'rev-parse', 'HEAD'], check=True,
                          capture_output=True, text=True).stdout.strip()
    if head != LIBMPEGH:
        raise SystemExit(f'expected libmpegh {LIBMPEGH}, found {head}')
    changes = subprocess.check_output(['git', '-C', str(checkout), 'status', '--porcelain',
                                       '--', 'CMakeLists.txt', 'decoder'])
    if changes:
        raise SystemExit('libmpegh build files or decoder differ from the pinned checkout')
    # Use one CMake target graph so the driver inherits the decoder's platform
    # headers. The pinned project recognises aarch64 but macOS reports arm64.
    project = build / 'driver-src'
    project.mkdir(exist_ok=True)
    (project / 'CMakeLists.txt').write_text("""cmake_minimum_required(VERSION 3.16)
project(HoaReference C)
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
    set(PLAT_PATH "${LIBMPEGH}/decoder/armv8")
endif()
add_subdirectory("${LIBMPEGH}" libmpegh EXCLUDE_FROM_ALL)
add_executable(hoa_reference "${DRIVER}")
target_link_libraries(hoa_reference PRIVATE ia_mpeghd_lib m)
""")
    binary = build / 'driver-build'
    subprocess.run(['cmake', '-S', str(project), '-B', str(binary), '-DCMAKE_BUILD_TYPE=Release',
                    f'-DLIBMPEGH={checkout}', f'-DDRIVER={DRIVER}',
                    f'-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE={build}'], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(['cmake', '--build', str(binary), '--target', 'hoa_reference', '--config', 'Release',
                    '-j4'], check=True, stdout=subprocess.DEVNULL)
    return build / 'hoa_reference'


def run(driver, mode, config, transports, payloads):
    header = b'OOAH' + struct.pack('<4I', mode, transports, len(payloads), len(config))
    data = header + config + b''.join(payloads)
    done = subprocess.run([str(driver)], input=data, capture_output=True, check=False)
    if done.returncode:
        raise SystemExit(done.stderr.decode())
    states = [json.loads(line) for line in done.stderr.decode().splitlines()]
    return np.frombuffer(done.stdout, '<f4').astype(np.float64), states


def coefficients(driver, field, units, dry, mode):
    payloads = []
    for au, unit in enumerate(units):
        absolute = unit['independent'] or unit.get('refresh', False)
        frame = bytes(field.metadata(absolute, unit['slots'], unit.get('vectors', b''), unit.get('prediction', '0')))
        pcm = np.array([ch[au*N:(au+1)*N] for ch in dry], '<f4')
        payloads.append(struct.pack('<I', len(frame)) + frame + pcm.tobytes())
    flat, states = run(driver, mode, bytes(field.descriptor()), field.transports, payloads)
    size = (field.order + 1)**2
    # Coefficient-major per AU, returned as [sample][ACN].
    return flat.reshape(len(units), size, N).transpose(0, 2, 1).reshape(-1, size), states


def render(driver, field, signal):
    size = signal.shape[1]
    frames = signal.reshape(-1, N, size).transpose(0, 2, 1)
    payloads = [np.ascontiguousarray(f, '<f4').tobytes() for f in frames]
    flat, states = run(driver, 2, bytes(field.descriptor()), field.transports, payloads)
    if states != [{'layout': 19, 'speakers': 12}]:
        raise SystemExit(f'unexpected rendered layout: {states}')
    return flat.reshape(len(payloads), 12, N).transpose(0, 2, 1).reshape(-1, 12)


def ooa_decode(library, field, units):
    with library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=field.config()) as reader:
        blocks = list(reader.decode(field.frame(**u) for u in units))
    size = (field.order + 1)**2
    pcm = np.stack([np.frombuffer(b.pcm.tobytes(), '<f4') for b in blocks])
    return pcm.reshape(len(units)*N, size).astype(np.float64)


def compare(a, b, labels):
    """Largest difference, where it is, and the first sample above FLOOR."""
    delta = np.abs(a - b)
    worst = np.unravel_index(int(np.argmax(delta)), delta.shape)
    above = np.argwhere(delta > FLOOR)
    first = None
    if len(above):
        t, k = (int(x) for x in above[0])
        first = {'au': t // N, 'sample': t % N, labels: k, 'a': float(a[t, k]), 'b': float(b[t, k])}
    per_au = [float(delta[i*N:(i+1)*N].max()) for i in range(len(delta) // N)]
    per_channel = [float(x) for x in delta.max(axis=0)]
    return {'max': float(delta.max()), 'at': {'au': int(worst[0]) // N, 'sample': int(worst[0]) % N,
                                             labels: int(worst[1])},
            'first_above_floor': first, 'per_au': per_au, 'per_' + labels: per_channel}


def first_divergence(a, b, noise):
    """First sample whose difference exceeds twice the matched-history noise."""
    delta = np.abs(a - b)
    hits = np.argwhere(delta > 2*noise)
    if not len(hits):
        return None
    t, k = (int(x) for x in hits[0])
    return {'au': t // N, 'sample': t % N, 'acn': k, 'difference': float(a[t, k] - b[t, k]),
            'threshold': 2*noise}


def history_report(driver, field, fields, states):
    # The stale history adds one fade-in on the vector slot in AU 1
    # and one fade-out on the direction-900 slot in AU 2.
    a = [(0, 7, 7/16)]
    stale = np.array(predicted(field, fields['formula'], [((), ()), ((), a), (a, ())]))
    fields = dict(fields, formula_stale=stale)
    original, reset = fields['libmpegh_original'], fields['libmpegh_reset']
    noise = float(np.abs(reset - fields['ooa']).max())
    pairs = [('ooa', 'formula'), ('ooa', 'libmpegh_original'), ('ooa', 'libmpegh_reset'),
             ('libmpegh_original', 'formula_stale'), ('libmpegh_original', 'libmpegh_reset')]
    speaker = {name: render(driver, field, signal) for name, signal in fields.items()}
    return {'frames': len(states['original']), 'acn': (field.order+1)**2,
            'state': states, 'speaker_layout': {'layout': 19, 'speakers': 12},
            'acn_n3d': {f'{x}-{y}': compare(fields[x], fields[y], 'acn') for x, y in pairs},
            'speaker_pcm': {f'{x}-{y}': compare(speaker[x], speaker[y], 'speaker') for x, y in pairs},
            'first_divergence': first_divergence(original, fields['ooa'], noise),
            'prediction_residual': compare(original - reset, stale - fields['formula'], 'acn')}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--library', required=True, type=Path, help='libooa built with OOA_MPEGH_HOA_NODES')
    parser.add_argument('--python', default=ROOT / 'python', type=Path)
    parser.add_argument('--nodes', required=True, type=Path, help='the local 900.txt the library was built with')
    parser.add_argument('--libmpegh', required=True, type=Path, help=f'libmpegh checkout at {LIBMPEGH}')
    parser.add_argument('--build', required=True, type=Path, help='scratch directory for libmpegh and the driver')
    parser.add_argument('--json', type=Path, help='write the full report here')
    args = parser.parse_args()

    sys.path.insert(0, str(args.python))
    import ooa
    library = ooa.Library(str(args.library))
    nodes = read_nodes(args.nodes)
    args.build.mkdir(parents=True, exist_ok=True)
    driver = build_driver(args.libmpegh.resolve(), args.build.resolve())

    report = {'libmpegh': LIBMPEGH, 'floor': FLOOR, 'cases': {}}
    for name, fixture in [('multiple', multiple), ('handoff', handoff),
                          ('interrupted', lambda n: handoff(n, interrupted=True)),
                          ('maximum', maximum), ('switched', switched), ('resumed', resumed),
                          ('regrouped', regrouped), ('reused_ambient', lambda n: reused(n, 'ambient')),
                          ('reused_empty', lambda n: reused(n, 'empty')), *SIGNED.items()]:
        field, units, expected = fixture(nodes)
        dry = [field.dry(slot, [(0, ())] * len(units)) for slot in range(field.transports)]
        decoded = ooa_decode(library, field, units)
        original, original_state = coefficients(driver, field, units, dry, 0)
        reset, reset_state = coefficients(driver, field, units, dry, 1)
        report['cases'][name] = {'frames': len(units), 'values': int(decoded.size),
                                 'ooa-formula': float(np.abs(decoded - expected).max()),
                                 'ooa-original': float(np.abs(decoded - original).max()),
                                 'ooa-reset': float(np.abs(decoded - reset).max())}
        if name in SIGNED:
            unsigned = np.array(fixture(nodes, gain=unsigned_gain)[2])
            fields = {'ooa': decoded, 'formula': np.array(expected), 'formula_unsigned': unsigned,
                      'libmpegh_original': original}
            speaker = {k: render(driver, field, v) for k, v in fields.items()}
            pairs = (('ooa', 'formula'), ('libmpegh_original', 'formula_unsigned'), ('ooa', 'libmpegh_original'))
            report['cases'][name]['signed'] = {
                domain: {f'{x}-{y}': compare(values[x], values[y], label) for x, y in pairs}
                for domain, values, label in (('acn_n3d', fields, 'acn'), ('speaker_pcm', speaker, 'speaker'))}
        if fixture is switched:
            fields = {'ooa': decoded, 'formula': np.array(expected),
                      'libmpegh_original': original, 'libmpegh_reset': reset}
            report.update(history_report(driver, field, fields, {'original': original_state, 'reset': reset_state}))

    text = json.dumps(report, indent=1, allow_nan=False)
    if args.json:
        args.json.write_text(text + '\n')
    summary = {k: {p: v['max'] for p, v in report[k].items()} for k in ('acn_n3d', 'speaker_pcm')}
    summary['cases'] = report['cases']
    summary['first_above_floor'] = report['acn_n3d']['ooa-libmpegh_original']['first_above_floor']
    summary['first_divergence'] = report['first_divergence']
    summary['prediction_residual'] = report['prediction_residual']['max']
    print(json.dumps(summary, indent=1))

    for name, case in report['cases'].items():
        if case['ooa-formula'] > FLOOR:
            raise SystemExit(f'{name}: disagreement with formula')
        if name in SIGNED:
            for domain, pairs in case['signed'].items():
                for pair in ('ooa-formula', 'libmpegh_original-formula_unsigned'):
                    if pairs[pair]['max'] > FLOOR:
                        raise SystemExit(f'{name} {domain} {pair}: error above {FLOOR}')
                if pairs['ooa-libmpegh_original']['max'] <= FLOOR:
                    raise SystemExit(f'{name} {domain}: the pinned reference unexpectedly reads signed gains')
            continue
        if name in HOLES:
            if min(case['ooa-original'], case['ooa-reset']) <= FLOOR:
                raise SystemExit(f'{name}: the pinned reference unexpectedly decodes source holes')
            continue
        if case['ooa-reset'] > FLOOR:
            raise SystemExit(f'{name}: disagreement with reset reference')
        if (case['ooa-original'] > FLOOR) != (name in ('switched', 'resumed')):
            raise SystemExit(f'{name}: unexpected agreement pattern with original reference')
    if report['prediction_residual']['max'] > FLOOR:
        raise SystemExit('reference difference disagrees with the predicted contribution')
    for domain in ('acn_n3d', 'speaker_pcm'):
        for pair in ('ooa-formula', 'ooa-libmpegh_reset', 'libmpegh_original-formula_stale'):
            if report[domain][pair]['max'] > FLOOR:
                raise SystemExit(f'{domain} {pair}: error above {FLOOR}')
        first, middle, last = report[domain]['libmpegh_original-libmpegh_reset']['per_au']
        if first != 0 or min(middle, last) <= FLOOR:
            raise SystemExit(f'{domain}: expected prediction-history differences in AUs 1 and 2')


if __name__ == '__main__':
    main()

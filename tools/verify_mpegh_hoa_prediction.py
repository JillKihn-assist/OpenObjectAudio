#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Locate where MPEG-H HOA spatial-prediction history differs between OOA,
the fixed libmpegh spatial layer and an independent formula.

The authored AUs come from tests/fixtures/mpegh_spatial_prediction.py. AU 0
holds direction 1 with a prediction, AU 1 holds only a scalar vector and
therefore no HOAPredictionInfo, and AU 2 returns to direction 900 with
PSPredictionActive = 0. The same HOAConfig, HOAFrame bits and transport PCM
drive libmpegh twice. "original" reuses the parsed frame structure as the
libmpegh decoder does. "reset" only clears ps_prediction_active before each
HOAFrame is read. The independent formula is evaluated twice as well, once
with the history that OOA documents and once with the endpoint that the
reused flag implies. All four ACN/N3D fields are rendered to CICP 19 with
the libmpegh HOA renderer for the speaker comparison.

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
from fixtures.mpegh_spatial_prediction import predicted, switched  # noqa: E402

LIBMPEGH = 'f7ff0ac78d4d83f0b853bf2dff2ef075c92724f8'
DRIVER = ROOT / 'tools/mpegh_hoa_spatial_reference.c'
# Float32 arithmetic in libmpegh and the 1.6e-6 idealized coarse grid of the
# fixture bound the agreement of matching histories.
FLOOR = 1e-6


def build_driver(checkout, build):
    head = subprocess.run(['git', '-C', str(checkout), 'rev-parse', 'HEAD'], check=True,
                          capture_output=True, text=True).stdout.strip()
    if head != LIBMPEGH:
        raise SystemExit(f'expected libmpegh {LIBMPEGH}, found {head}')
    library = build / 'libmpegh' / 'libia_mpeghd_lib.a'
    if not library.is_file():
        subprocess.run(['cmake', '-S', str(checkout), '-B', str(build / 'libmpegh'),
                        '-DCMAKE_BUILD_TYPE=Release'], check=True, stdout=subprocess.DEVNULL)
        subprocess.run(['cmake', '--build', str(build / 'libmpegh'), '--target', 'ia_mpeghd_lib',
                        '--config', 'Release', '-j4'], check=True, stdout=subprocess.DEVNULL)
        if not library.is_file():
            library = next((build / 'libmpegh').rglob('libia_mpeghd_lib.a'))
    driver = build / 'mpegh_hoa_spatial_reference'
    subprocess.run(['cc', '-O2', '-std=gnu11', '-I', str(checkout / 'decoder'), '-o', str(driver),
                    str(DRIVER), str(library), '-lm'], check=True)
    return driver


def run(driver, mode, config, transports, payloads):
    data = b'OOAH' + struct.pack('<4I', mode, transports, len(payloads), len(config)) + config
    for payload in payloads:
        data += payload
    done = subprocess.run([str(driver)], input=data, capture_output=True, check=False)
    if done.returncode:
        raise SystemExit(done.stderr.decode())
    states = [json.loads(line) for line in done.stderr.decode().splitlines()]
    return np.frombuffer(done.stdout, '<f4').astype(np.float64), states


def coefficients(driver, field, units, transports, dry, mode):
    payloads = []
    for au, unit in enumerate(units):
        frame = bytes(field.metadata(unit['independent'] or unit.get('refresh', False), unit['slots'],
                                        unit.get('vectors', b''), unit.get('prediction', '0')))
        pcm = np.array([dry[ch][au*N:(au+1)*N] for ch in range(transports)], '<f4')
        payloads.append(struct.pack('<I', len(frame)) + frame + pcm.tobytes())
    flat, states = run(driver, mode, bytes(field.descriptor()), transports, payloads)
    size = (field.order + 1)**2
    # Coefficient-major per AU, returned as [sample][ACN].
    return flat.reshape(len(units), size, N).transpose(0, 2, 1).reshape(-1, size), states


def render(driver, field, transports, signal):
    size = signal.shape[1]
    frames = signal.reshape(-1, N, size).transpose(0, 2, 1)
    payloads = [np.ascontiguousarray(f, '<f4').tobytes() for f in frames]
    flat, states = run(driver, 2, bytes(field.descriptor()), transports, payloads)
    speakers = states[0]['speakers']
    return flat.reshape(len(payloads), speakers, N).transpose(0, 2, 1).reshape(-1, speakers), states[0]


def ooa_decode(library, field, units):
    with library.mpegh_reader(hoa=True, input_mode='access_unit', raw_config=field.config()) as reader:
        blocks = list(reader.decode(field.frame(**u) for u in units))
    size = (field.order + 1)**2
    return np.concatenate([np.frombuffer(b.pcm.tobytes(), '<f4').reshape(-1, size) for b in blocks]).astype(np.float64)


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
    # The library pins its own table. Read the same file without the pin check.
    nodes = [tuple(map(float, line.split()[:3])) for line in args.nodes.read_text('ascii').splitlines()]
    args.build.mkdir(parents=True, exist_ok=True)
    driver = build_driver(args.libmpegh.resolve(), args.build.resolve())

    field, units, documented = switched(nodes)
    transports = field.transports
    dry = [field.dry(slot, [(0, ())] * len(units)) for slot in range(transports)]
    decoded = ooa_decode(library, field, units)
    original, original_state = coefficients(driver, field, units, transports, dry, 0)
    reset, reset_state = coefficients(driver, field, units, transports, dry, 1)

    # Independent formula, both histories. Endpoints are (slot, coarse node, gain).
    a = [(0, 7, 7/16)]
    base = field.interpolated(_base_targets(field, nodes))
    formula = np.array(documented)
    stale = np.array(predicted(field, base, [((), a), (a, a), (a, ())]))
    # The contribution that only the stale history adds: AU 1 fades a in on
    # the vector slot, AU 2 fades it out on the direction-900 slot.
    added = stale - formula

    fields = {'ooa': decoded, 'formula': formula, 'libmpegh_original': original,
              'libmpegh_reset': reset, 'formula_stale': stale}
    pairs = [('ooa', 'formula'), ('ooa', 'libmpegh_original'), ('ooa', 'libmpegh_reset'),
             ('libmpegh_reset', 'formula'), ('libmpegh_original', 'formula_stale'),
             ('libmpegh_original', 'formula')]
    report = {'libmpegh': LIBMPEGH, 'floor': FLOOR, 'frames': len(units), 'acn': (field.order+1)**2,
              'state': {'original': original_state, 'reset': reset_state},
              'acn_n3d': {f'{x}-{y}': compare(fields[x], fields[y], 'acn') for x, y in pairs},
              # Matching histories leave only float32 noise between OOA and the reset reference.
              'first_divergence': first_divergence(original, decoded, float(np.abs(reset - decoded).max())),
              'stale_contribution': compare(added, np.zeros_like(added), 'acn')}

    speaker = {}
    for name, signal in fields.items():
        speaker[name], layout = render(driver, field, transports, signal)
    report['speaker_layout'] = layout
    report['speaker_pcm'] = {f'{x}-{y}': compare(speaker[x], speaker[y], 'speaker') for x, y in pairs}

    text = json.dumps(report, indent=1)
    if args.json:
        args.json.write_text(text + '\n')
    summary = {k: {p: round(v['max'], 9) for p, v in report[k].items()} for k in ('acn_n3d', 'speaker_pcm')}
    print(json.dumps(summary, indent=1))
    print(json.dumps({'first_above_floor': report['acn_n3d']['ooa-libmpegh_original']['first_above_floor'],
                      'first_divergence': report['first_divergence']}))


def _base_targets(field, nodes):
    from fixtures.mpegh_directions import n3d
    words = bytes(range(0, 225, 28))
    return [(n3d(*nodes[0]),), (field.column(words),), (n3d(*nodes[899]),)]


if __name__ == '__main__':
    main()

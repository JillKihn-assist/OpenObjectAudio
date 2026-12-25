#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline two-level comparison of the HOA + FDP vectors with third-party decoders.

Transport level: the SCE payloads of each sequence, without the HOA
extension, are decoded as a bed by OOA, by Ittiam libmpegh f7ff0ac
(ia_mpeghd_testbench) and by Fraunhofer mpeghdec 4448b69 (mpeghDecoder),
and compared with the integer FDP reference.

Scene level: the HOAConfig and HOAFrame bits of the same sequence drive
the libmpegh f7ff0ac spatial decoder through tools/mpegh_hoa_spatial_reference.c,
once with libmpegh's own transport PCM (an independent chain from bits to
ACN/N3D) and once with the reference transport PCM. OOA decodes the
complete HOA AUs. libmpegh also decodes the complete HOA AUs
and renders them to CICP 19, which is compared with OOA's ACN/N3D rendered
by the libmpegh HOA renderer.

None of this runs in CTest. The decoders, the libmpegh checkout, the FDP
ROM and the direction table stay outside the repository.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
sys.path.insert(0, str(ROOT / 'tools'))
from fixtures import mpegh_bed  # noqa: E402
from fixtures import mpegh_hoa_fdp_vectors as vectors  # noqa: E402
from fixtures.mpegh_fd import N  # noqa: E402
from fixtures.mpegh_fdp import taps  # noqa: E402
from fixtures.mpegh_hoa_fdp import BEDS, PLANS, case, hoa_metadata  # noqa: E402
from mpegh_directions import read_nodes  # noqa: E402
from mpegh_mp4 import SYNC, packet, wrap  # noqa: E402
from verify_mpegh_fdp import LIBMPEGH_BED_TAIL, decoder_pcm  # noqa: E402
from verify_mpegh_hoa_prediction import build_driver, render, run  # noqa: E402

# Full HOA to CICP 19 emits 784 samples of the last AU in libmpegh f7ff0ac.
LIBMPEGH_HOA_TAIL = 240
# Float32 arithmetic in libmpegh. mpeghdec writes 24-bit PCM.
FLOOR, FRAUNHOFER = 1e-6, 2e-4


def stream(config, aus):
    return SYNC + packet(1, config) + b''.join(packet(2, au) for au in aus)


def movie(config, aus):
    samples = [packet(2, au) for au in aus]
    samples[0] = packet(1, config) + samples[0]
    return wrap(*samples, sync=[True] + [False] * (len(samples) - 1))[0]


def decode(library, aus, **options):
    with library.mpegh_reader(input_mode='access_unit', **options) as reader:
        blocks = list(reader.decode(aus))
    width = blocks[0].channels
    return np.array([x for b in blocks for x in b.pcm], np.float64).reshape(-1, width)


def summary(a, b):
    if a.shape != b.shape:
        raise ValueError(f'PCM shape mismatch: {a.shape} vs {b.shape}')
    n = len(a)
    delta = np.abs(a - b)
    t, k = np.unravel_index(int(np.argmax(delta)), delta.shape)
    return {'samples': int(n), 'max': float(delta.max()), 'au': int(t) // N, 'sample': int(t) % N,
            'channel': int(k), 'per_au': [float(delta[i:i + N].max()) for i in range(0, n, N)]}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--library', required=True, help='libooa built with OOA_MPEGH_FDP (and HOA nodes)')
    parser.add_argument('--python', default=ROOT / 'python', type=Path)
    parser.add_argument('--rom', required=True, help='libmpegh f7ff0ac decoder/ia_core_coder_rom.c')
    parser.add_argument('--nodes', help='900.txt of the library build; without it the direction sequences are skipped')
    parser.add_argument('--ittiam', required=True, help='ia_mpeghd_testbench')
    parser.add_argument('--fraunhofer', required=True, help='mpeghDecoder')
    parser.add_argument('--libmpegh', required=True, type=Path, help='clean libmpegh f7ff0ac checkout')
    parser.add_argument('--build', required=True, type=Path, help='scratch directory for the spatial driver')
    parser.add_argument('--json', type=Path)
    args = parser.parse_args()
    sys.path.insert(0, str(args.python))
    import ooa
    library = ooa.Library(args.library)
    s1, s2 = taps(args.rom)
    nodes = read_nodes(args.nodes) if args.nodes else None
    args.build.mkdir(parents=True, exist_ok=True)
    driver = build_driver(args.libmpegh.resolve(), args.build.resolve())
    report = {}
    with tempfile.TemporaryDirectory() as tmp:
        for name, plan in PLANS.items():
            if plan.nodes and nodes is None:
                continue
            work = Path(tmp) / name
            work.mkdir()
            entries = getattr(vectors, name)
            payloads = [bytes.fromhex(a) for a, _, _ in entries]
            plain = [bytes.fromhex(b) for _, b, _ in entries]
            frames = [f for _, _, f in entries]
            field, _, expected = case(name, frames, s1, s2, nodes)
            count = field.transports
            cicp, sequence = BEDS[count]
            bed = mpegh_bed.config(cicp, sequence=sequence)
            # Transport level.
            want = np.array(field.transport_pcm)
            ours = decode(library, plain, raw_config=bed, bed=True)
            (work / 'bed.mhas').write_bytes(stream(bed, plain))
            (work / 'bed.mp4').write_bytes(movie(bed, plain))
            subprocess.run([args.ittiam, f'-ifile:{work / "bed.mhas"}', f'-ofile:{work / "ia.wav"}',
                            '-pcmsz:32', f'-cicp:{cicp}'], check=True, capture_output=True)
            subprocess.run([args.fraunhofer, '-if', work / 'bed.mp4', '-of', work / 'fh.wav', '-tl', str(cicp)],
                           check=True, capture_output=True)
            ittiam = decoder_pcm(work / 'ia.wav', len(want), count, tail=LIBMPEGH_BED_TAIL)
            fraunhofer = decoder_pcm(work / 'fh.wav', len(want), count)
            # Scene level.
            scene = decode(library, payloads, hoa=True, raw_config=field.config())
            truth = np.array(expected)
            metadata = [hoa_metadata(payload) for payload in payloads]

            def spatial(transport):
                frames_in = []
                for au, frame in enumerate(metadata):
                    pcm = np.ascontiguousarray(transport[au * N:(au + 1) * N].T, '<f4')
                    frames_in.append(len(frame).to_bytes(4, 'little') + frame + pcm.tobytes())
                flat, _ = run(driver, 0, bytes(field.descriptor()), count, frames_in)
                size = (field.order + 1)**2
                return flat.reshape(len(frames_in), size, N).transpose(0, 2, 1).reshape(-1, size)

            # The testbench ends 496 samples short of the last AU. Pad with
            # zeros; only the samples it wrote enter the chain comparison.
            written = len(ittiam)
            padded = np.zeros_like(want)
            padded[:written] = ittiam
            chain = spatial(padded)[:written]
            ideal = spatial(want)
            result = {
                'aus': len(payloads), 'transports': count, 'acn': (field.order + 1)**2,
                'transport': {'ooa-reference': summary(ours, want), 'libmpegh-reference': summary(ittiam, want[:written]),
                              'mpeghdec-reference': summary(fraunhofer, want),
                              'ooa-libmpegh': summary(ours[:written], ittiam), 'peak': float(np.abs(want).max()),
                              'libmpegh_samples': int(written)},
                'scene': {'ooa-reference': summary(scene, truth),
                          'ooa-libmpegh_chain': summary(scene[:written], chain),
                          'libmpegh_spatial_on_reference-reference': summary(ideal, truth),
                          'peak': float(np.abs(truth).max())},
            }
            # Complete HOA AUs through libmpegh, rendered to CICP 19.
            (work / 'hoa.mhas').write_bytes(stream(field.config(), payloads))
            subprocess.run([args.ittiam, f'-ifile:{work / "hoa.mhas"}', f'-ofile:{work / "hoa.wav"}',
                            '-pcmsz:32', '-cicp:19'], check=True, capture_output=True)
            speakers = decoder_pcm(work / 'hoa.wav', len(scene), 12, tail=LIBMPEGH_HOA_TAIL)
            rendered = render(driver, field, scene)
            result['speaker_cicp19'] = {'libmpegh_full-ooa_rendered': summary(speakers, rendered[:len(speakers)])}
            report[name] = result
            print(name, json.dumps({level: {k: v['max'] if isinstance(v, dict) else v for k, v in result[level].items()}
                                    for level in ('transport', 'scene', 'speaker_cicp19')}))
    if args.json:
        args.json.write_text(json.dumps(report, indent=1) + '\n')
    for name, result in report.items():
        checks = [result['transport'][k]['max'] <= FLOOR for k in ('ooa-reference', 'libmpegh-reference', 'ooa-libmpegh')]
        checks.append(result['transport']['mpeghdec-reference']['max'] <= FRAUNHOFER)
        checks += [v['max'] <= FLOOR for k, v in result['scene'].items() if k != 'peak']
        checks.append(result['speaker_cicp19']['libmpegh_full-ooa_rendered']['max'] <= FLOOR)
        if not all(checks):
            raise SystemExit(f'{name}: difference above the floor')


if __name__ == '__main__':
    main()

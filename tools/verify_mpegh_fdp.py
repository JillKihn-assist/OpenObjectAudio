#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Offline comparison of the FDP vectors with two complete third-party MPEG-H decoders.

Ittiam libmpegh f7ff0ac (ia_mpeghd_testbench, raw MHAS in, 32-bit WAVE out) and
Fraunhofer mpeghdec 4448b69 (mpeghDecoder, mhm1 MP4 in, 24-bit WAVE out) decode
the authored streams to CICP 2, or the one-SCE streams to CICP 1. OOA decodes
the same access units. Neither decoder runs in CTest; build them outside the
source tree. Object streams are rendered by both decoders, so their dry object
signals are compared only within tests/mpegh_fdp.py. The ORDER variants keep
the quantized spectra fixed to isolate FDP, TNS and the tns_on_lr flag.
"""
import argparse
from dataclasses import replace
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))

from author_mpegh_fdp import Writer  # noqa: E402
from extract_mpegh_aac import Tables  # noqa: E402
from fixtures.mpegh_fd import align  # noqa: E402
from fixtures import mpegh_bed  # noqa: E402
from fixtures import mpegh_fdp_vectors as vectors  # noqa: E402
from mpegh_mp4 import STEREO, SYNC, packet, wrap  # noqa: E402

# The pinned libmpegh testbench emits 528 samples of the last bed AU.
LIBMPEGH_BED_TAIL = 496


def order_variant(tables, *, fdp=True, tns=True, tns_on_lr=False):
    writer = Writer(tables)
    aus = []
    for _, frame in vectors.ORDER:
        if not fdp:
            frame = replace(frame, channels=tuple(replace(ch, fdp=None) for ch in frame.channels))
        if not tns:
            frame = replace(frame, tns=(None, None))
        aus.append(align(writer.frame(frame, tns_on_lr=tns_on_lr)))
    return aus


def cases():
    """Yield name, AU payloads, configuration, reader options and target CICP layout."""
    for name in ('VOICED', 'SWITCHES', 'NARROW', 'TRANSITIONS', 'ORDER', 'LIMITS'):
        yield name, [bytes.fromhex(code) for code, _ in getattr(vectors, name)], STEREO, {}, 2
    for name in ('MONO_LOW', 'MONO_LOW_MIRROR', 'MONO_HIGH', 'MONO_SWITCH'):
        yield name, [bytes.fromhex(code) for code, _ in getattr(vectors, name)], mpegh_bed.config(1), dict(bed=True), 1

    tables = Tables()
    yield 'ORDER_NO_FDP', order_variant(tables, fdp=False), STEREO, {}, 2
    yield 'ORDER_NO_TNS', order_variant(tables, tns=False), STEREO, {}, 2
    yield 'ORDER_LR', order_variant(tables, tns_on_lr=True), STEREO, {}, 2


def wave(path):
    data = Path(path).read_bytes()
    fmt, body = data.index(b'fmt '), data.index(b'data')
    channels, bits = struct.unpack('<H', data[fmt + 10:fmt + 12])[0], struct.unpack('<H', data[fmt + 22:fmt + 24])[0]
    size = struct.unpack('<I', data[body + 4:body + 8])[0]
    raw = data[body + 8:body + 8 + size]
    if bits == 32:
        return np.frombuffer(raw, '<i4').reshape(-1, channels) / 2 ** 31
    b = np.frombuffer(raw, np.uint8).reshape(-1, 3).astype(np.int32)
    v = b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16)
    return np.where(v >= 2 ** 23, v - 2 ** 24, v).reshape(-1, channels) / 2 ** 23


def decoder_pcm(path, samples, channels, *, tail=0):
    """Require the expected layout and all samples up to the known decoder tail."""
    pcm = wave(path)
    minimum = samples - tail
    if pcm.shape[1] != channels or not minimum <= len(pcm) <= samples:
        raise ValueError(f'{path}: got {pcm.shape}, expected {minimum} to {samples} samples '
                         f'with {channels} channels')
    return pcm


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library', help='libooa of an OOA_MPEGH_FDP build')
    parser.add_argument('--ittiam', required=True, help='ia_mpeghd_testbench')
    parser.add_argument('--fraunhofer', required=True, help='mpeghDecoder')
    args = parser.parse_args()
    sys.path.insert(0, str(ROOT / 'python'))
    import ooa
    library = ooa.Library(args.library)
    for name, aus, config, options, cicp in cases():
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            with library.mpegh_reader(input_mode='access_unit', raw_config=config, **options) as reader:
                ours = np.array([x for block in reader.decode(aus) for x in block.pcm]).reshape(len(aus) * 1024, cicp)
            (work / 'in.mhas').write_bytes(SYNC + packet(1, config) + b''.join(packet(2, au) for au in aus))
            samples = [packet(2, au) for au in aus]
            samples[0] = packet(1, config) + samples[0]
            movie, _ = wrap(*samples, sync=[True] + [False] * (len(samples) - 1))
            (work / 'in.mp4').write_bytes(movie)
            subprocess.run([args.ittiam, f'-ifile:{work / "in.mhas"}', f'-ofile:{work / "ia.wav"}',
                            '-pcmsz:32', f'-cicp:{cicp}'], check=True, capture_output=True)
            subprocess.run([args.fraunhofer, '-if', work / 'in.mp4', '-of', work / 'fh.wav', '-tl', str(cicp)],
                           check=True, capture_output=True)
            peak = abs(ours).max()
            for label, path, tail in (('libmpegh', work / 'ia.wav', LIBMPEGH_BED_TAIL),
                                      ('mpeghdec', work / 'fh.wav', 0)):
                theirs = decoder_pcm(path, len(ours), cicp, tail=tail)
                n = len(theirs)
                diff = abs(ours[:n] - theirs)
                frames = [float(diff[i:i + 1024].max()) for i in range(0, n, 1024)]
                print(f'{name:12} {label}: {n} samples, peak {peak:.4g}, max |diff| {diff.max():.3g}, '
                      f'per AU {", ".join(f"{d:.2g}" for d in frames)}')


if __name__ == '__main__':
    main()

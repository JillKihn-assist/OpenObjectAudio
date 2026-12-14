# SPDX-License-Identifier: Apache-2.0
"""Optional offline TrueHD checks on artist-supplied MKV releases.

Pass a build directory and one or both local files. The files are not bundled.
Refestramus — “Storms,” from Morri's Rock Boutique. Anthepriz — “Afraid of
Deers (2025 version),” from We Have Just Come to the Paradise.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


# File SHA-256, global stream, section lengths in PCM frames. The independent
# truehd 0.9.0 reference (truehdd e004cb7) selected presentation 3 for every AU.
# Hash signed 24-bit little-endian samples interleaved by slot. Concatenating
# section bytes for a digest makes no assumption about audio in a PTS gap.
RELEASES = {
    '345dea2c8ea8a8df06f7c1fb8d70c411381e6bf248138bb7ecbe06e62ecfda75': [
        (1, [15014094], '0b37be7b2be1adaa39554ed5385a8d70a713ee13e94434998c36e01bc2151b33')],
    '98467584c849fe318bde7e2a85f3c676a5777d49f02bdfb1c988fca036b465c4': [
        (1, [163320, 12924880], 'a9c37dae14a1b3ecd965885c56f712c4c987d20a317ded35502b1abeff5fbd2a'),
        (2, [163320, 12924880], '47d551015c9dea0b015f8cf59cb879ec461d5252bd9ce8dd1d46f2e7f05b9c4d')],
}


def update(digest, path):
    with path.open('rb') as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b''):
            digest.update(chunk)


def verify(build, src, directory, render):
    media = hashlib.sha256()
    update(media, src)
    if media.hexdigest() not in RELEASES:
        raise ValueError(f'unknown release file: {src}')
    for track, sections, expected in RELEASES[media.hexdigest()]:
        digest = hashlib.sha256()
        for section, frames in enumerate(sections):
            args = ['--stream', str(track)]
            if len(sections) > 1:
                args += ['--segment', str(section)]
            raw = directory / 'source.s24le'
            subprocess.run([build / 'ooa_truehd_decode', '--presentation', '3', *args, src, raw], check=True)
            if raw.stat().st_size != frames * 16 * 3:
                raise ValueError(f'unexpected frame or channel count on stream {track}, section {section}')
            update(digest, raw)
            raw.unlink()
            if render and section == len(sections) - 1:
                compare_ranges(build, src, directory, args, frames)
        if digest.hexdigest() != expected:
            raise ValueError(f'fourth presentation differs on stream {track}: {digest.hexdigest()}')
        print(src.name, track, sum(sections), digest.hexdigest(), flush=True)


def compare_ranges(build, src, directory, selection, frames):
    # These encoders omit the outer offset. Exercise a late checkpoint
    # and the final partial AU, including the headphone delay compensation.
    start = frames - 4096
    schedule = directory / 'cuts.tsv'
    schedule.write_text(f'{start} 4096\n', encoding='ascii')
    for target, stride in [('7.1.4', 48), ('binaural', 8)]:
        opts = [*selection, '--assume-au-offset', '--target', target]
        seq, cut = directory / 'sequential.f32le', directory / 'indexed.f32le'
        subprocess.run([build / 'ooa_truehd_render', *opts, '--start-sample', str(start), src, seq], check=True)
        stats = json.loads(subprocess.check_output([build / 'ooa_truehd_seek', *opts, '--ranges',
                                                    schedule, '--max-checkpoints', '32', src, cut]))
        if (stats['frames'] != frames or seq.stat().st_size != stride * 4096
                or cut.read_bytes() != seq.read_bytes()):
            raise ValueError(f'{target} seek differs from sequential render')
        seq.unlink()
        cut.unlink()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('files', type=Path, nargs='+')
    parser.add_argument('--render', action='store_true', help='also compare 7.1.4 and headphone seeks')
    options = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        for source in options.files:
            verify(options.build, source, Path(tmp), options.render)

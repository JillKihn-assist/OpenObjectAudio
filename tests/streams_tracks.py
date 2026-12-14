# SPDX-License-Identifier: Apache-2.0
"""Compare coded tracks with their elementary files using the offline DTS vectors.

python3 -B tests/streams_tracks.py build/ooa_streams vectors --ffmpeg /path/to/ffmpeg
"""

import argparse
import json
import subprocess
import tempfile
from pathlib import Path

from truehd_render_clock import stream


HERE = Path(__file__).parent


def compare(tool, vectors, ffmpeg, work):
    def mux(name, sources, edit=False):
        target = work / name
        args = [ffmpeg, '-nostdin', '-v', 'error', '-xerror']
        if edit:
            # Hide three 512-sample AUs on the first track at 48 kHz.
            args.extend(['-itsoffset', '-0.032'])
        for fmt, source in sources:
            args.extend(['-f', fmt, '-i', source])
        for index in range(len(sources)):
            args.extend(['-map', f'{index}:0'])
        if edit:
            args.extend(['-avoid_negative_ts', 'disabled', '-use_editlist', '1'])
        subprocess.run([*args, '-c', 'copy', target], check=True, timeout=30)
        return target

    def invoke(action, codec, source, index=None, reject=False, *, options=()):
        args = [tool, action, codec, source]
        dest = work / 'result.bin'
        if action != 'inspect':
            args.append(dest)
        if index is not None:
            args.extend(['--coded-stream', str(index)])
        args.extend(options)
        proc = subprocess.run(args, capture_output=True, timeout=30)
        if reject:
            if proc.returncode <= 0 or dest.exists() or proc.stdout:
                raise AssertionError(f'invalid selection succeeded or left output: {args}')
            return
        if proc.returncode:
            raise AssertionError(f'{args}: {proc.stderr.decode(errors="replace")}')
        data = b''
        if action != 'inspect':
            data = dest.read_bytes()
            dest.unlink()
            if not data:
                raise AssertionError(f'empty output: {args}')
        return proc.stdout, data

    sources = [('dts', vectors / 'x_714_24.dts'), ('dts', vectors / 'ma_71_24.dts')]
    operations = [('inspect', 'dts'), ('pack', 'dts-hd'), ('decode', 'dts')]
    references = []
    for (_, source), channels in zip(sources, (12, 8)):
        reference = {op: invoke(*op, source) for op in operations}
        rows = [json.loads(row) for row in reference['inspect', 'dts'][0].splitlines()]
        if len(rows) != 24 or sum(row['bytes'] for row in rows) != source.stat().st_size:
            raise AssertionError(f'incomplete DTS access units: {source}')
        report, samples = reference['decode', 'dts']
        pcm = json.loads(report)
        if ((pcm['channels'], pcm['frames'], pcm['fallback_units']) != (channels, 24 * 512, 0)
                or len(samples) != channels * 24 * 512 * 4 or not any(samples)):
            raise AssertionError(f'unexpected DTS decode: {pcm}')
        references.append(reference)

    for ext in ('mkv', 'mp4', 'mov'):
        container = mux('dual.' + ext, sources, edit=ext == 'mov')
        for index, reference in enumerate(references):
            for op, expected in reference.items():
                if invoke(*op, container, index) != expected:
                    raise AssertionError(f'{container.name} stream {index}: {op} differs from elementary input')
            # Start at AU 12, where the height vector first uses all speakers.
            select, warm = ['--coded-stream', str(index)], ['--preroll', '12']
            options = select + warm if index == 0 else warm + select
            summary, suffix = invoke('decode', 'dts', container, options=options)
            full, samples = reference['decode', 'dts']
            info = json.loads(full)
            expected = dict(info, preroll_units=12, access_units=12, frames=12 * 512,
                            height_units=12 if index == 0 else 0)
            if json.loads(summary) != expected or suffix != samples[12 * 512 * info['channels'] * 4:]:
                raise AssertionError(f'{container.name} stream {index}: preroll differs from sequential PCM')
            print(f'{container.name} stream {index}: AU offsets, IEC bursts, PCM and preroll exact')

    # A leading subtitle distinguishes absolute stream indices from audio ordinals.
    caption = work / 'caption.srt'
    caption.write_text('1\n00:00:00,000 --> 00:00:00,100\nAudio\n', encoding='utf-8')
    truehd = work / 'audio.thd'
    truehd.write_bytes(stream(49 * 40))
    audio = [('ac3', HERE / 'c_api_mono.ac3'), ('eac3', HERE / 'c_api_room.ec3'), ('truehd', truehd)]
    mixed = mux('mixed.mkv', [('srt', caption), *audio, sources[0]])
    for index, (codec, source) in enumerate(audio, 1):
        if invoke('pack', codec, mixed, index) != invoke('pack', codec, source):
            raise AssertionError(f'{mixed.name} stream {index}: {codec} carrier mismatch')
    if invoke('inspect', 'dts', mixed, 4) != references[0]['inspect', 'dts']:
        raise AssertionError('wrong DTS track after non-audio stream')
    print('mixed.mkv: AC-3, E-AC-3 and TrueHD carriers exact, absolute DTS index verified')

    invoke('inspect', 'dts', mixed, 0, reject=True)  # Subtitle.
    invoke('decode', 'dts', mixed, 1, reject=True)   # AC-3.
    invoke('pack', 'ac3', mixed, 2, reject=True)     # E-AC-3.
    for invalid in (5, -1, '4x'):
        invoke('pack', 'dts-hd', mixed, invalid, reject=True)
    print('wrong type, missing stream and malformed indices rejected without output')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('vectors', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as directory:
        compare(args.tool.resolve(), args.vectors, args.ffmpeg, Path(directory))

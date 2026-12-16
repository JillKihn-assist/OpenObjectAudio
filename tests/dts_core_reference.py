# SPDX-License-Identifier: Apache-2.0
"""Compare native Core synthesis with independent FFmpeg encodes and decodes."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile

from streams_oracle import encode, worker
from fixtures.dts_embedded import embedded, split_core


def core_frames(data):
    units = []
    pos = 0
    while pos < len(data):
        if data[pos:pos + 4] != bytes.fromhex('7ffe8001'):
            raise AssertionError('expected BE16 Core')
        size = 1 + (int.from_bytes(data[pos+5:pos+8], 'big') >> 4 & 0x3fff)
        units.append(data[pos:pos+size])
        pos += size
    return units


def in_asset(tool, ff, data, rate, channels, original):
    units = core_frames(data)
    source = b''.join(embedded(units, 19, channels, rate))
    if worker(tool, 'dts-core', source, 'decode')[0] != original:
        raise AssertionError('in-asset Core PCM differs from the separate substream')
    # Compare the recovered IEC bytes with the muxer's original input.
    # A 512-sample carrier reserves 16 bytes for the preamble and gap.
    oversized = max(map(len, units)) > 2032
    wire = worker(tool, 'dts-compatible', source, reject=oversized, options=('--presentation', '0'))
    if oversized:
        return 0
    reference = subprocess.check_output([*ff, '-f', 'dts', '-i', 'pipe:0', '-c:a', 'copy',
                                         '-f', 'spdif', 'pipe:1'], input=data)
    if len(reference) != 2048 * len(units) or wire != reference:
        raise AssertionError('recovered Core carrier differs from FFmpeg spdif')
    return len(reference)


def dual_mono(tool, ff, data, rate):
    # Two distinct tones encoded without SUMF or a header CRC. Keep
    # their original compressed samples and declare A+B on every AU.
    dual = bytearray(data)
    offset = 0
    while offset < len(dual):
        h = dual[offset:offset + 13]
        if h[:4] != bytes.fromhex("7ffe8001") or h[4] & 2 or h[12] & 0x20 or (h[7] & 15) or h[8] >> 6 != 2:
            raise AssertionError("expected independent L/R Core coding")
        dual[offset + 8] = (h[8] & 63) | 0x40
        offset += 1 + (int.from_bytes(h[5:8], 'big') >> 4 & 0x3fff)
    fixed = subprocess.check_output([*ff, '-flags', '+bitexact', '-f', 'dts', '-i', 'pipe:0',
                                     '-f', 'f32le', 'pipe:1'], input=dual)
    for ch, mode in enumerate(('dts-mono-a', 'dts-mono-b')):
        raw, info = worker(tool, mode, dual, 'decode')
        expected = b''.join(fixed[i:i + 4] for i in range(ch * 4, len(fixed), 8))
        if raw != expected or info['sample_rate'] != rate or info['speakers'] != ['FC']:
            raise AssertionError(f'{mode}, {rate} Hz: selected signal differs from reference')
    return len(fixed) // 4


def compare_pcm(ff, data, raw, frames, roles, label):
    count = len(roles)
    signal_samples, sub_samples, peak = 0, 0, 0
    command = ['-f', 'dts', '-i', 'pipe:0', '-f', 'f32le', 'pipe:1']
    fixed = subprocess.check_output([*ff, '-flags', '+bitexact', *command], input=data)
    if len(raw) != len(fixed) or len(raw) != count * frames * 4:
        raise AssertionError(f'{label}: wrong number of samples')
    # The fixed-point decoder uses a different LFE filter. The
    # floating-point path uses the D.8 response for this channel.
    if 'LFE' in roles:
        floating = subprocess.check_output([*ff, '-cpuflags', '0', *command], input=data)
        if len(floating) != len(raw):
            raise AssertionError(f'{label}: wrong LFE length')
    for i, ((actual,), (ref,)) in enumerate(zip(struct.iter_unpack('<f', raw),
                                                 struct.iter_unpack('<f', fixed))):
        role = roles[i % count]
        if role == 'LFE':
            value, = struct.unpack_from('<f', floating, 4 * i)
            error = abs(value - actual) * 2**23
            if not error <= 2:
                raise AssertionError(f'{label}: LFE sample {i // count}, {error} Q23 units')
            peak = max(peak, error)
            sub_samples += 1
        elif actual != ref:
            raise AssertionError(f'{label}: {role} sample {i // count}, {actual} vs {ref}')
        else:
            signal_samples += 1
    return signal_samples, sub_samples, peak


def compare_spans(tool, ffmpeg, fixture):
    # FFmpeg sees the original Core only. OOA receives a split header,
    # uneven continuation sizes and inherited ExSS static fields.
    ff = [ffmpeg, '-nostdin', '-v', 'error']
    stereo = transmitted = 0
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        subprocess.run([fixture, root], check=True)
        for distance in (2, 4, 8):
            original = core_frames((root / f'core-span-{distance * 512}.dts').read_bytes())
            for rate, sfreq in ((32000, 3), (44100, 8), (48000, 13)):
                units = [c[:8] + bytes([(c[8] & 0xc3) | sfreq << 2]) + c[9:] for c in original]
                data = b''.join(units)
                source = b''.join(part for unit in units for part in split_core(
                    unit, distance, cuts=(4, *range(256, len(unit), 128)), inherit=True, rate=rate))
                pcm, info = worker(tool, 'dts-core', source, 'decode')
                if info['sample_rate'] != rate or info['core_frames'] != len(units):
                    raise AssertionError(info)
                main, _, _ = compare_pcm(ff, data, pcm, len(units) * distance * 512,
                                         ['FL', 'FR'], f'{rate} Hz, {distance} fragments')
                stereo += main
                if rate == 48000 and distance in (2, 4):
                    wire = worker(tool, 'dts-compatible', source, options=('--presentation', '0', '--chunk-frames', '63'))
                    reference = subprocess.check_output([*ff, '-f', 'dts', '-i', 'pipe:0', '-c:a', 'copy',
                                                         '-f', 'spdif', 'pipe:1'], input=data)
                    if wire != reference or len(wire) != len(units) * distance * 512 * 4:
                        raise AssertionError(f'IEC mismatch for {distance} fragments')
                    transmitted += len(wire)
        data = (root / 'core-span-51.dts').read_bytes()
        units = core_frames(data)
        source = b''.join(piece for c in units for piece in split_core(c, 8, channels=6, inherit=True))
        pcm, _ = worker(tool, 'dts-core', source, 'decode')
        main, lfe, peak = compare_pcm(ff, data, pcm, len(units) * 4096,
                                      ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs'], '5.1, 8 fragments')
    print(f'Split Core: {stereo} stereo and {main} surround primary samples exact, '
          f'{lfe} LFE samples with peak difference {peak:g} Q23 units, {transmitted} IEC bytes exact')


def compare(tool, ffmpeg):
    ff = [ffmpeg, '-nostdin', '-v', 'error']
    layouts = {1: ['FC'], 2: ['FL', 'FR'], 4: ['FL', 'FR', 'Ls', 'Rs'],
               5: ['FL', 'FR', 'FC', 'Ls', 'Rs'], 6: ['FL', 'FR', 'FC', 'LFE', 'Ls', 'Rs']}
    frames = 512 * 16
    signal_samples, sub_samples, mono_samples, peak = 0, 0, 0, 0
    bursts, transmitted = 0, 0
    for rate in (32000, 44100, 48000):
        for kbps in (768, 1509):
            for count, roles in layouts.items():
                label = f'{rate} Hz {kbps} kbit/s {roles}'
                data = encode(ff, 'dts', rate, count, frames, kbps)
                if count == 2:
                    mono_samples += dual_mono(tool, ff, data, rate)
                raw, info = worker(tool, 'dts-core', data, 'decode')
                if (info['sample_rate'], info['frames'], info['speakers']) != (rate, frames, roles):
                    raise AssertionError(f'{label}: {info}')
                size = in_asset(tool, ff, data, rate, count, raw)
                bursts += bool(size)
                transmitted += size
                main, lfe, error = compare_pcm(ff, data, raw, frames, roles, label)
                signal_samples += main
                sub_samples += lfe
                peak = max(peak, error)
    print(f'30 streams, {signal_samples} primary samples exact, '
          f'{sub_samples} LFE samples with peak difference {peak:g} Q23 units')
    print(f'6 dual-mono streams, {mono_samples} selected A+B samples exact')
    print(f'30 in-asset Core streams matched separate PCM, {bursts} IEC streams, {transmitted} bytes exact')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path)
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--fixture', type=Path, help='ooa_dts_host_fixture for split Core checks')
    args = parser.parse_args()
    compare(args.tool, args.ffmpeg)
    if args.fixture:
        compare_spans(args.tool, args.ffmpeg, args.fixture)

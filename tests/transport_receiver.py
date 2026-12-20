# SPDX-License-Identifier: Apache-2.0
"""Receive complete Type IV profile 0 carriers offline. See docs/TRANSPORT_API.md."""
import argparse
from array import array
from collections import Counter
from dataclasses import replace
from fractions import Fraction
from hashlib import sha256
from io import BytesIO
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from cli_tests import wav_payload
from dts_express import amplitude, chunk, le, subwoofer, tonal, wrap
from dts_express_container import express, movie, pcm_track
from dts_standalone_xll_cli import standalone
from fixtures.dts_embedded import packet, split
from streams_cli import xll_ramps
from verify_dts_transport import cases, packets


# Omniphony spdif 0.1.1 and harletty-bridge 0.9.0 (GPL-3.0-or-later),
# plus Omniphony's locked log 0.4.34 (MIT OR Apache-2.0).
PINS = {
    'parser.rs': '76b86cef6cde9dbdc789c9606c00c7fe924a90dc894c841a56508302c6286d9d',
    'burst.rs': '3243cda260507b0514aa6655e3413b434d621822d7364f773e93830db153f1f8',
    'dts_spdif.rs': 'bb76cdd8479661823225e04ba48de007122cc27441bbde3377a917e15a17110e',
    'log.crate': 'f9f8bd3e56ce4dfc153cf470fffbfa98c7620958b312ca5c3a4b8d5181fd13c6',
}


def build(refs, root):
    for name, expected in PINS.items():
        data = (refs / name).read_bytes()
        if sha256(data).hexdigest() != expected:
            raise ValueError(f'{name}: expected SHA-256 {expected}')
        (root / name).write_bytes(data)
    (root / 'receiver.rs').write_bytes(Path(__file__).with_suffix('.rs').read_bytes())
    subprocess.run(['tar', '-xzf', 'log.crate'], check=True, cwd=root)
    subprocess.run(['rustc', '--edition=2021', '--crate-type=rlib', '--crate-name=log',
                    'log-0.4.34/src/lib.rs'], check=True, cwd=root)
    subprocess.run(['rustc', '--edition=2024', '--extern', 'log=liblog.rlib', 'receiver.rs'],
                   check=True, cwd=root)
    return root / 'receiver'


def prefetch(track):
    # Two independently decodable groups, with different ramps after the restart.
    # Carry the first four bytes of one frame and 1536 of the other one AU early.
    def group(a, b, c, n):
        def au(data, static=False, offset=0):
            return packet([b''], links=(None,), kind=17, rate=track.rate, static=static, extra=data, offset=offset)
        return au(a, static=True), au(b + c[:n]), au(c[n:], offset=None)

    first, middle, last = (split(unit)[1] for unit in track.samples)
    return replace(track, samples=group(first, middle, last, 4) + group(last, middle, first, 1536))


def tracks(root):
    for name, track, clock, modes in cases(root):
        if track.fourcc in (b'dtsl', b'dtse'):
            yield name, track, clock, [n for n, _, _ in modes]
        if name == 'xll-96':
            yield 'xll-prefetch', prefetch(track), clock, [2, 8]
    yield 'xll-height', standalone(root / 'xll-top-front.dts', 8, layout=0x2f), 48000, [8]
    yield 'lbr-51', express(channels=6), 48000, [2]
    # All three extended frame sizes span 128 ms at the respective sample rates.
    for rate, flags in ((12000, 4), (24000, 4), (24000, 12), (48000, 12)):
        yield f'lbr-{rate}-band-{flags}', express(rate, flags=flags), 32000, [2]


def receive(receiver, wire, track, byte_rate, lead=0):
    result = BytesIO(subprocess.check_output([receiver], input=wire))
    times, restored = [], []
    for i, original in enumerate(track.samples):
        start, length = struct.unpack('<QI', result.read(12))
        au = result.read(length)
        if au != original or length != len(original):
            raise AssertionError(f'receiver payload differs at AU {i}')
        times.append(Fraction(start - lead, byte_rate))
        restored.append(au)
    times.append(Fraction(len(wire) - lead, byte_rate))
    if result.read() or times != [Fraction(i * track.ticks, track.clock) for i in range(len(times))]:
        raise AssertionError(f'receiver clock or packet count differs: {times}')
    return times, replace(track, samples=tuple(restored))


def transmit(tool, root, label, track, clock, lanes):
    src, dst = root / f'{label}.es', root / f'{label}-{lanes}.iec'
    src.write_bytes(b''.join(track.samples))
    fmt = 'dts-hd' if lanes == 8 else 'dts-hd-2ch'
    info = json.loads(subprocess.check_output([tool, 'pack', fmt, src, dst, '--chunk-frames', '257']))
    if (info['carrier_rate_hz'], info['carrier_channels']) != (clock * 4, lanes):
        raise AssertionError(f'{dst.name}: carrier configuration differs')
    return dst.read_bytes(), 2 * lanes * clock * 4


def decode(ffmpeg, track, times, *, container=None, expected=None, pcm=None):
    # Framehash lists one decoded PCM frame per AU in sample time.
    source = ['-i', container, '-map', '0:1'] if container else ['-f', 'dts', '-i', 'pipe:0']
    output = ['-f', 'f32le', pcm] if pcm else []
    report = subprocess.check_output([
        ffmpeg, '-nostdin', '-y', '-xerror', '-v', 'error', '-flags', '+bitexact', *source,
        '-c:a', 'pcm_f32le', '-f', 'framehash', 'pipe:1', *output],
        input=None if container else b''.join(track.samples))
    lines = report.decode().splitlines()
    base, = [Fraction(row.partition(':')[2].strip()) for row in lines if row.startswith('#tb ')]
    rows = [line.split(',') for line in lines if not line.startswith('#')]
    if base != Fraction(1, track.rate) or len(rows) != len(track.samples):
        raise AssertionError(report)
    frames, pts_errors = 0, []
    if pcm:
        expected = pcm.read_bytes()
    for (_, _, pts, count, length, digest), start, end in zip(rows, times, times[1:]):
        if int(pts) * base != start:
            pts_errors.append((frames, int(pts)))
        if int(count) * base != end - start or int(length) != int(count) * track.waveforms * 4:
            raise AssertionError(f'PCM duration or size differs at {pts}')
        if digest.strip() == sha256(bytes(int(length))).hexdigest():
            raise AssertionError(f'empty PCM at {pts}')
        if expected is not None:
            at = frames * track.waveforms * 4
            if digest.strip() != sha256(expected[at:at + int(length)]).hexdigest():
                raise AssertionError(f'PCM differs at {frames}')
        frames += int(count)
    return frames, pts_errors


def xll_master(name, track):
    # Signed Q23 ramps in output order. The parallel mix uses 16-bit surrounds.
    if name == 'xll-parallel':
        return b''.join(struct.pack('<f', (-1 if t % 2 else 1) * gain * (1301 * c + 1000 * au + t) / 2**23)
                        for au in range(3) for t in range(512)
                        for c, gain in ((2, 1), (3, 1), (1, 16), (6, 256), (4, 256), (5, 256)))
    order = {2: (0, 1), 6: (1, 2, 0, 5, 3, 4), 8: (1, 2, 0, 3, 6, 7, 4, 5)}[track.waveforms]
    if name == 'xll-height':
        order = (1, 2, 0, 5, 3, 4, 6, 7)
    if name == 'xll-prefetch':
        ramps = xll_ramps(order, 3, 1024, (), ())
        size = 1024 * 2 * 4
        return ramps + b''.join(ramps[i*size:(i+1)*size] for i in (2, 1, 0))
    muted = {'xll-delay': (0,), 'xll-switch': (1, 4, 5)}.get(name, ())
    return xll_ramps(order, len(track.samples), track.ticks * track.rate // track.clock,
                     muted, (2, 6) if name == 'xll-switch' else ())


def native(cli, root, name, track, times, totals):
    # Decode the receiver's AUs verbatim. Derive cuts from the measured Pa clock.
    src, wave, cuts = root / 'received.dts', root / 'output.wav', root / 'cuts.txt'
    src.write_bytes(b''.join(track.samples))
    option = '--dts-native-xll' if track.fourcc == b'dtsl' else '--dts-native-express'
    target = '5.1.2-top-front' if name == 'xll-height' else {2: '2.0', 6: '5.1', 8: '7.1'}[track.waveforms]
    cmd = [cli, 'render', src, option, '--target', target, '-o', wave, '--overwrite']
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    pcm = wav_payload(wave)
    rows = [json.loads(line) for line in wave.with_suffix('.wav.jsonl').read_text().splitlines()]
    frames = [row for row in rows if row['type'] == 'frame']
    width = track.waveforms * 4
    if len(frames) != len(track.samples) or len(pcm) != times[-1] * track.rate * width:
        raise AssertionError(f'{name}: incorrect native output length')
    pos = 0
    for i, (row, au, a, b) in enumerate(zip(frames, track.samples, times, times[1:])):
        if ((row['au'], row['source_byte'], row['access_unit_bytes'], row['sample_rate'], row['start_sample'],
             row['sample_count']) != (i, pos, len(au), track.rate, a * track.rate, (b - a) * track.rate)
                or row['compatibility_fallback']):
            raise AssertionError(f'{name}: native AU {i} differs from the receiver: {row}')
        pos += len(au)
    boundaries = [int(t * track.rate) for t in times]
    windows = [(boundaries[-1] - 29, 29)]
    windows += [(t - 7, 43) for t in reversed(boundaries[1:-1])]
    windows += [(0, 19), windows[1] if len(windows) > 1 else windows[0]]
    cuts.write_text(''.join(f'{a} {n}\n' for a, n in windows), encoding='ascii')
    subprocess.run([*cmd, '--ranges', cuts, '--interval', str(boundaries[1])],
                   check=True, stdout=subprocess.DEVNULL)
    if wav_payload(wave) != b''.join(pcm[a*width:(a+n)*width] for a, n in windows):
        raise AssertionError(f'{name}: native seek differs from sequential playback')
    totals.update(native_aus=len(frames), native_frames=boundaries[-1],
                  ranges=len(windows), range_frames=sum(n for _, n in windows))
    return pcm


def lbr_snr(track, native_pcm, reference, extended):
    # The nominal and 3/2-length variants use the same number of tone cycles per AU.
    # Compare only coincident samples. A 32 kHz 5.0 reference has no LFE.
    actual, other = array('f', native_pcm), array('f', reference)
    if sys.byteorder == 'big':
        actual.byteswap()
        other.byteswap()
    channels = track.waveforms
    order = (0, 1, 2, 4, 5) if extended and channels == 6 else range(channels)
    step, ref_step = (3, 2) if extended else (1, 1)
    samples = track.ticks * track.rate // track.clock
    count = samples // step
    if len(other) != len(track.samples) * count * ref_step * len(order):
        raise AssertionError('LBR reference length differs')
    for i in range(len(track.samples)):
        a = i * samples * channels
        b = i * count * ref_step * len(order)
        for j, ch in enumerate(order):
            y = actual[a+ch:a+samples*channels:step*channels]
            x = other[b+j:b+count*ref_step*len(order):ref_step*len(order)]
            power = sum(s*s for s in x)
            error = sum((u-v)**2 for u, v in zip(x, y))
            # Require at least 20 dB on the shared grid and 29 dB at the same rate.
            if not power > 0 or not error <= power * 10**(-2 if extended else -2.9):
                raise AssertionError(f'LBR AU {i}, channel {ch}: power={power}, error={error}')
            yield 10 * math.log10(power / error) if error else math.inf
        if extended and channels == 6:
            level = amplitude(actual[a+3:a+samples*channels:channels], 6)
            if not 0.08 < level < 0.12:
                raise AssertionError(f'extended LFE at AU {i}: {level}')


def synchronized(track):
    first, sync, *_ = track.samples
    return replace(track, samples=(first,) + (sync,) * (len(track.samples) - 1))


def surround(track, sync):
    # Change the scale factors on each AU, including the two continuations
    # without a sync word. Repeating a previous tone block changes the waveform.
    tones = tonal(5).removeprefix(chunk(14, le(37, 6) * 6))
    samples = tuple(wrap(subwoofer() + chunk(14, le(level, 6) * 6) + tones, static=i == 0,
                         init=2 if not i else int(sync or i % 2))
                    for i, level in enumerate((37, 30, 40, 34, 31, 39)))
    return replace(track, samples=samples)


def extended_reference(track):
    # FFmpeg 9.1 lacks LBRDurationMod. Author a separate 128 ms reference at
    # 2/3 the PCM rate. The main channels have identical physical frequencies.
    ref = express(track.rate * 2 // 3)
    if track.waveforms == 6:
        samples = tuple(wrap(tonal(5), groups=7, sample_code=2, static=i == 0, init=1 if i else 2)
                        for i in range(len(track.samples)))
        return replace(ref, samples=samples, waveforms=5)
    return synchronized(ref)


def verify(args, root):
    receiver = build(args.refs, root)
    subprocess.run([args.fixture, root], check=True)
    stats, snrs = {}, {'same_rate': [], 'shared_grid': []}
    reference = root / 'ffmpeg.f32le'
    for name, track, clock, lanes_list in tracks(root):
        xll = track.fourcc == b'dtsl'
        extended = not xll and bool(track.udts[19] & 0x40)
        master = xll_master(name, track) if xll else None
        variants = [(name, track, xll and name not in ('xll-delay', 'xll-switch', 'xll-parallel'))]
        if not xll and not extended:
            plain, synced = ((surround(track, False), surround(track, True)) if track.waveforms == 6
                             else (track, synchronized(track)))
            variants = [(name, plain, False), (name + '-sync', synced, True)]
        continuation = None
        for label, source, direct in variants:
            for lanes in lanes_list:
                wire, byte_rate = transmit(args.tool, root, label, source, clock, lanes)
                times, received = receive(receiver, wire, source, byte_rate)
                units = received.samples
                totals = stats.setdefault(source.fourcc.decode(), Counter())
                totals.update(configs=1, aus=len(units), carrier_bytes=len(wire), au_bytes=sum(map(len, units)))
                if direct:
                    frames, gaps = decode(args.ffmpeg, received, times, expected=master,
                                          pcm=reference if not xll and args.cli else None)
                    totals.update(pcm_aus=len(units), pcm_frames=frames, raw_pcm_pts_mismatches=len(gaps))
                    if name == 'xll-prefetch':
                        check_prefetch(args, root, received, times, master, gaps, receiver, wire, byte_rate, totals)
                    elif gaps:
                        raise AssertionError(f'{label}: FFmpeg PTS differs: {gaps}')
                if not args.cli:
                    continue
                pcm = native(args.cli, root, label, received, times, totals)
                if xll:
                    if array('f', pcm) != array('f', master):
                        raise AssertionError(f'{label}: received XLL differs from authored ramps')
                    totals.update(master_samples=len(pcm) // 4)
                elif extended:
                    _, gaps = decode(args.ffmpeg, extended_reference(track), times, pcm=reference)
                    if gaps:
                        raise AssertionError(f'{label}: 128 ms reference clock differs: {gaps}')
                    snrs['shared_grid'].extend(lbr_snr(track, pcm, reference.read_bytes(), True))
                elif not direct:
                    continuation = pcm
                else:
                    if pcm != continuation:
                        raise AssertionError(f'{name}: sync-only and no-sync LBR PCM differ')
                    snrs['same_rate'].extend(lbr_snr(track, continuation, reference.read_bytes(), False))
    for name, measurements in snrs.items():
        if measurements:
            stats[name] = dict(channel_aus=len(measurements), min_db=round(min(measurements), 2),
                               max_db=round(max(measurements), 2))
    print(json.dumps(stats, indent=2))


def check_prefetch(args, root, received, times, master, gaps, receiver, wire, byte_rate, totals):
    # A continuation has no local XLL sync. FFmpeg 9.1 omits its duration in
    # the raw demuxer. Compare the same bytes on a separate 90 kHz MP4 timeline.
    raw = json.loads(subprocess.check_output([
        args.ffprobe, '-v', 'error', '-f', 'dts', '-show_entries', 'packet=pts,duration,pos,size:stream=time_base',
        '-of', 'json', 'pipe:0'], input=b''.join(received.samples)))
    base = Fraction(raw['streams'][0]['time_base'])
    if len(raw['packets']) != len(received.samples):
        raise AssertionError('raw XLL packet count differs')
    pos, missing, expected = 0, 0, []
    for row, au, a, b in zip(raw['packets'], received.samples, times, times[1:]):
        if (int(row['pos']), int(row['size'])) != (pos, len(au)):
            raise AssertionError(f'raw XLL boundary differs at {pos}')
        pos += len(au)
        if missing:
            expected.append((a * received.rate, (a - missing) * received.rate))
        if 'duration' not in row and 'pts' not in row and not split(au)[1].startswith(bytes.fromhex('41a29547')):
            missing += b - a
            totals['raw_packets_without_clock'] += 1
        elif (row['pts'] * base, row['duration'] * base) != (a - missing, b - a):
            raise AssertionError(f'raw XLL packet clock differs at {a}')
    if gaps != expected:
        raise AssertionError(f'raw XLL PCM clock differs from demuxed timing: {gaps} vs {expected}')
    if gaps:
        print(f'FFmpeg raw XLL PTS (carrier, decoded): {gaps}')
    container = root / 'prefetch.mp4'
    container.write_bytes(movie(pcm_track(), received, fragmented=True, fragment_size=2)[0])
    base, records = packets(args.ffprobe, container)
    if len(records) != len(received.samples):
        raise AssertionError('fragmented MP4 packet count differs')
    for record, au, a, b in zip(records, received.samples, times, times[1:]):
        if (record['pts'] * base, record['duration'] * base, record['data_hash']) != (
                a, b - a, 'SHA256:' + sha256(au).hexdigest()):
            raise AssertionError(f'fragmented MP4 packet differs at {a}')
    _, errors = decode(args.ffmpeg, received, times, container=container, expected=master)
    if errors:
        raise AssertionError(f'fragmented MP4 PTS differs: {errors}')

    # Restart the external scanner in the preceding burst's padding.
    start = int(times[3] * byte_rate)
    suffix = replace(received, samples=received.samples[3:])
    clock, restarted = receive(receiver, wire[start-7:], suffix, byte_rate, lead=7)
    frames, errors = decode(args.ffmpeg, restarted, clock, expected=master[len(master)//2:])
    if errors:
        raise AssertionError(f'cold receiver PTS differs: {errors}')
    totals.update(mp4_aus=len(records), restart_aus=len(restarted.samples), restart_frames=frames)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--refs', type=Path, required=True, help='directory containing the four pinned inputs')
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--ffprobe', default='ffprobe')
    parser.add_argument('--cli', type=Path, help='optional ooa executable with native XLL, Express and range rendering')
    args = parser.parse_args()
    for exe in (args.ffmpeg, args.ffprobe):
        print(subprocess.check_output([exe, '-version'], text=True).splitlines()[0])
    with tempfile.TemporaryDirectory() as directory:
        verify(args, Path(directory))

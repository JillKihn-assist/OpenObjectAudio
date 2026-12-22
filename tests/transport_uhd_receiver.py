# SPDX-License-Identifier: Apache-2.0
"""Offline Type IV reception with bitstream-decoders, Amlogic, Media3 and MediaInfoLib."""
import argparse
from array import array
from collections import Counter
from fractions import Fraction
from hashlib import sha256
from io import BytesIO
from itertools import accumulate, zip_longest
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_dts_transport import ADAPTERS, PINS as REFERENCE_PINS, cases, movie, mp4, packets, pcm_track


PINS = {
    # bitstream-decoders 0.2.2, 3c562ba23def223131a43e10cbcb7c4a4f504b22, LGPL-3.0-or-later.
    'iec.rs': '40d0f1df4b791d03c1be75c7339520926cfd887af35eefca14b64875730952d5',
    'iec61937.rs': 'cd9ad23fc3c5527768ee88341f8f18b274b6a1618d01a8449c55bd9b63054263',
}

# Amlogic X88 Pro HAL, b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c, Apache-2.0.
AML_PIN = 'ba52a6862e0a76cb73f7eb6e1eb0362a1481383c0eaad768026d51ecc14a940d'

# MAX_DTS_FRAME_LENGTH in the pinned HAL (lines 44 and 1159). Its input
# buffer holds the extracted audio chunk, not the entire IEC period.
AML_CHUNK_LIMIT = 32768


def build(refs, root, cc):
    for name, digest in PINS.items():
        data = (refs / name).read_bytes()
        if sha256(data).hexdigest() != digest:
            raise ValueError(f'{name}: expected SHA-256 {digest}')
        (root / name).write_bytes(data)
    (root / 'receiver.rs').write_bytes(Path(__file__).with_suffix('.rs').read_bytes())
    subprocess.run(['rustc', '--edition=2024', 'receiver.rs'], check=True, cwd=root)
    return root / 'receiver', build_scanner(refs, root, cc)


def build_scanner(refs, root, cc):
    data = (refs / 'aml_dtsx_dec_api.c').read_bytes()
    if sha256(data).hexdigest() != AML_PIN:
        raise ValueError(f'aml_dtsx_dec_api.c: expected SHA-256 {AML_PIN}')
    # Keep the original notice, constants, byte swap, sync and frame scanners,
    # and the input read block immediately before the vendor codec call.
    src = data.splitlines(keepends=True)
    (root / 'aml_scan.inc').write_bytes(b''.join(src[:15] + src[43:87] + src[302:310] + src[331:634]))
    (root / 'aml_read.inc').write_bytes(b''.join(src[1417:1438]))
    adapter = Path(__file__).resolve().with_suffix('.c')
    subprocess.run([cc, '-std=c11', '-I', root, adapter, '-o', root / 'scanner'], check=True)
    return root / 'scanner'


def build_media3(refs, root, android_jar):
    paths = [root, android_jar]
    for name, digest in REFERENCE_PINS.items():
        if name.startswith('media3/'):
            path = refs / name
            if sha256(path.read_bytes()).hexdigest() != digest:
                raise ValueError(f'{name}: expected SHA-256 {digest}')
            paths.append(path)
    cp = os.pathsep.join(map(str, paths))
    subprocess.run(['javac', '-cp', cp, '-d', root, ADAPTERS / 'Media3Receiver.java'], check=True)
    return ['java', '-Djava.awt.headless=true', '-Xmx32m', '-cp', cp, 'Media3Receiver']


def read_native(result):
    oversize, frames = struct.unpack('<QI', result.read(12))
    units = []
    for _ in range(frames):
        size, = struct.unpack('<I', result.read(4))
        units.append(result.read(size))
    return oversize, tuple(units)


def sequences(result, wire_bytes, byte_rate, totals, fefe):
    """IEC 61937-5 AMD1 Tables 6 and 7. Only the receiver's burst records are available here."""
    index = offset = 0
    au = bytearray()
    while header := result.read(12):
        at, pc, length = struct.unpack('<QHH', header)
        code = (pc >> 8) & 7
        if at != offset or pc & ~0x700 != 0x811 or code > 5:
            raise AssertionError(f'expected profile 1 at {offset}, received Pc={pc:#x} at {at}')
        period = 4 * (512, 1024, 2048, 4096, 8192, 16384)[code]
        padded = length + length % 2
        payload = result.read(padded)
        if not 2 <= length <= period - 16 or len(payload) != padded or any(payload[length:]):
            raise AssertionError(f'invalid payload at {at}')
        control = payload[0]
        config = ((1, 2, 4, 8)[(control >> 5) & 3], (8, 4, 2, 1)[control & 3], period)
        if not index:
            start, first = at, config
        if control & 0x80 or (control >> 2) & 7 != index or config != first:
            raise AssertionError(f'invalid MBControl or period at {at}')
        if fefe:
            size = int.from_bytes(payload[10:12], 'big')
            if not size or size + 12 != length:
                raise AssertionError(f'invalid audio chunk length at {at}')
            au.extend(payload[12:length])
        else:
            au.extend(payload[1:length])
        totals.update(bursts=1, odd_payloads=length % 2,
                      odd_nonzero_tail=int(length % 2 and payload[length - 1] != 0))
        offset += period
        index += 1
        count, delay, _ = config
        if index == count:
            yield bytes(au), count, delay, Fraction(start, byte_rate), Fraction(offset, byte_rate)
            au.clear()
            index = 0
    if index or offset != wire_bytes:
        raise AssertionError(f'incomplete sequence or trailing carrier at {offset}')


def scan(scanner, wire, period, subtype):
    result = BytesIO(subprocess.check_output([scanner, str(period)], input=wire))
    chunks = []
    for _ in range(len(wire) // period):
        found, size = struct.unpack('<BH', result.read(3))
        if found != subtype:
            raise AssertionError(f'Amlogic detected {found:#x} instead of {subtype:#x}')
        chunks.append(result.read(size))
    return tuple(chunks)


def scanner_records(command, data):
    result = BytesIO(subprocess.check_output(command, input=data))
    while header := result.read(6):
        start, size = struct.unpack('<IH', header)
        yield start, result.read(size)


def stream_chunks(scanner, wire, first, *, defer=False):
    mode = 'stream-fefe-deferred' if defer else 'stream-fefe'
    return scanner_records([scanner, mode, str(first)], wire)


def stream(scanner, wire, origin=0, *, first=2, defer=False):
    # 8 bytes of preamble plus 12 bytes of FEFE header before each chunk.
    reads = stream_chunks(scanner, wire, first, defer=defer)
    return [(origin + start - 20, data) for start, data in reads]


def reads_pd(wire, pa, start, data):
    # A partial wrapper can make this HAL read Pd bytes starting at the
    # length word itself. Check the actual cursor and bytes.
    length = int.from_bytes(wire[pa + 6:pa + 8], 'little')
    words = array('H', wire[pa + 6:pa + 6 + length + length % 2])
    words.byteswap()
    return start == pa + 6 and data == words.tobytes()[:length]


def check_frame_split(scanner, wire, lanes, bursts, totals):
    # One interleaved frame first. The period is a multiple of 512, so
    # subsequent writes split every burst at the same relative position.
    received = list(stream_chunks(scanner, wire, 2 * lanes))
    if len(received) != len(bursts):
        raise AssertionError('HAL burst count changed with the first read size')
    for (start, data), (pa, expected) in zip(received, bursts):
        if (start, data) == (pa + 20, expected):
            totals.update(amlogic_frame_split_chunks=1)
            continue
        if lanes != 8 or not reads_pd(wire, pa, start, data):
            raise AssertionError(f'unexpected HAL read at {start} after a {lanes}-lane frame')
        totals.update(amlogic_frame_split_pd_reads=1)
    if stream(scanner, wire, first=2 * lanes, defer=True) != bursts:
        raise AssertionError(f'wrong deferred read after a {lanes}-lane frame')
    totals.update(amlogic_deferred_chunks=len(bursts))


def check_packets(bursts, byte_rate, wire_bytes, count, timeline):
    # Measure intervals between observed Pa positions, including all stuffing.
    base, records = timeline
    starts = [Fraction(pa, byte_rate) for pa, _ in bursts[::count]] + [Fraction(wire_bytes, byte_rate)]
    if len(starts) != len(records) + 1:
        raise AssertionError('unexpected number of received sequences')
    for i, record in enumerate(records):
        digest = sha256()
        for _, data in bursts[i * count:(i + 1) * count]:
            digest.update(data)
        if (starts[i], starts[i + 1] - starts[i], 'SHA256:' + digest.hexdigest()) != (
                base * record['pts'], base * record['duration'], record['data_hash']):
            raise AssertionError(f'Type IV sequence {i} differs from FFprobe')


def check_mediainfo(reader, scanner, wire, bursts, byte_rate, timeline, rate, totals):
    from transport_mediainfo import check_frames, check_smoothing

    lookahead = bursts[0][1]
    frames = reader.frames(bursts, lookahead)
    if check_smoothing(frames, timeline[1]):
        totals.update(mediainfo_pbr_packets=len(timeline[1]), mediainfo_pbr_blocks=len(frames))
        return
    check_frames(frames, bursts, byte_rate, len(wire), timeline, rate)
    totals.update(mediainfo_aus=len(frames), mediainfo_chunks=len(bursts))

    # Restart in stuffing just before the previous pass's last (orphan) chunk.
    # The elementary parser must skip that chunk and reacquire the next sync AU.
    start = bursts[-1][0] - 30
    resumed = stream(scanner, wire[start:] + wire, start)
    if resumed != [bursts[-1]] + [(len(wire) + pa, data) for pa, data in bursts]:
        raise AssertionError('X88 did not recover the trailing fragment and next stream')
    frames = reader.frames(resumed, lookahead)
    check_frames(frames, resumed, byte_rate, 2 * len(wire), timeline, rate, origin=len(wire))
    totals.update(mediainfo_restarts=1, mediainfo_resumed_aus=len(frames))


def media3_samples(media3, segments, mime, rate, channels=None):
    source = bytearray(struct.pack('>I', len(segments)))
    for chunks in segments:
        source.extend(struct.pack('>I', len(chunks)))
        for time_us, data in chunks:
            source.extend(struct.pack('>qH', time_us, len(data)) + data)
    for row in subprocess.check_output(media3, input=source).decode().splitlines():
        group, last, timestamp, flag, length, digest, codec, hz, count = row.split()
        if codec != mime or int(hz) != rate or (channels is not None and int(count) != channels):
            raise AssertionError(f'unexpected Media3 format: {codec} {hz} Hz {count} channels')
        yield int(group), int(last), int(timestamp), int(flag), length, 'SHA256:' + digest


def check_media3_lbr(media3, result, native, wire_bytes, byte_rate, timeline, track, totals):
    # Match the Rust sniffer's Pa positions with the dedicated unwrapper's AUs.
    starts = []
    while header := result.read(12):
        pa, _, pd = struct.unpack('<QHH', header)
        result.seek(pd + pd % 2, 1)
        starts.append(pa)
    bursts = list(zip(starts, native, strict=True))
    check_packets(bursts, byte_rate, wire_bytes, 1, timeline)

    # Split the first ExSS sync after three bytes, then cross AU boundaries.
    # Repeat the first AU for a timestamp after the final continuation.
    raw = b''.join(native) + native[0]
    first, step = 3, 1024
    origin = [(0, raw[:first])] + [(-1, raw[i:i + step]) for i in range(first, len(raw), step)]
    anchored = [(pa * 1000000 // byte_rate, data) for pa, data in bursts]
    tail = [(0, b''.join(native[1:]))]
    rows = list(media3_samples(media3, [origin, anchored, tail], 'audio/vnd.dts.hd;profile=lbr',
                               track.rate, track.waveforms))
    base, records = timeline
    pts = [int(base * p['pts'] * 1000000) for p in records]
    elapsed = list(accumulate((int(base * p['duration'] * 1000000) for p in records), initial=0))
    expected = []
    end = 0
    for packet, time_us in zip(records + records[:1], elapsed, strict=True):
        end += int(packet['size'])
        expected.append((0, (end - first + step - 1) // step, time_us, packet))
    expected.extend((1, i, pts[i], packet) for i, packet in enumerate(records))
    # After seek the same reader retains the format and duration. A fresh
    # reader emits the same bytes as key frames but supplies neither.
    expected.extend((2, 0, elapsed[i] - elapsed[1], records[i]) for i in range(1, len(records)))
    cold = media3_samples(media3, [tail], 'unset', 0, 0)
    for actual, reference in ((rows, expected), (cold, [(0, 0, 0, p) for p in records[1:]])):
        for row, (group, chunk, timestamp, packet) in zip(actual, reference, strict=True):
            if row != (group, chunk, timestamp, 1, packet['size'], packet['data_hash']):
                raise AssertionError(f'Media3 LBR sample differs at group {group} chunk {chunk}: {row}')
    totals.update(ffprobe_aus=len(records), media3_origin_only_aus=len(records), media3_timed_aus=len(records),
                  media3_pts_differences=sum(rows[i][2] != t for i, t in enumerate(pts)),
                  media3_inherited_intervals=len(records) - 1, media3_resumed_aus=len(records) - 1,
                  media3_cold_unconfigured_aus=len(records) - 1)


def check_media3(media3, scanner, wire, bursts, byte_rate, count, timeline, totals):
    base, records = timeline
    # First run with a single time origin, then timestamp only first bursts
    # using their Pa offset and MBControl index. Neither run joins fragments.
    segments = [(bursts, 0, len(records)), (bursts, 0, len(records))]
    if count > 1:
        # Interrupt the last burst of AU 6 two bytes into its audio chunk.
        # Restart in stuffing, 30 bytes before the final (orphan) chunk of
        # predictive AU 9. The reader has to find sync AU 10 itself.
        end = bursts[7 * count - 1][0] + 22
        start = bursts[10 * count - 1][0] - 30
        prefix = stream(scanner, wire[:end])
        suffix = stream(scanner, wire[start:], start)
        if prefix != bursts[:7 * count - 1] or suffix != bursts[10 * count - 1:]:
            raise AssertionError('HAL emitted a partial chunk or missed a burst on restart')
        segments += [(prefix, 0, 6), (suffix, 10, len(records))]

    source, expected = [], []
    for segment, (chunks, first, stop) in enumerate(segments):
        source.append([])
        for pa, data in chunks:
            anchor = pa == 0 if segment == 0 else (wire[pa + 9] & 0x1c) == 0
            time_us = pa * 1000000 // byte_rate if anchor else -1
            source[-1].append((time_us, data))
        for i in range(first, stop):
            packet = records[i]
            # The callback must follow consumption of the AU's last chunk.
            last = (i - first + 1) * count - 1 + int(segment == 3)
            expected.append((segment, last, int(base * packet['pts'] * 1000000),
                             int('K' in packet['flags']), packet['size'], packet['data_hash']))

    rows = list(media3_samples(media3, source, 'audio/vnd.dts.uhd;profile=p2', 48000))
    if len(rows) != len(expected):
        raise AssertionError(f'Media3 emitted {len(rows)} of {len(expected)} samples')
    previous = None
    for i, (row, (segment, chunk, time_us, key, size, digest)) in enumerate(zip(rows, expected)):
        group, last, timestamp, flag, length, value = row
        if (group, last, flag, length, value) != (segment, chunk, key, size, digest):
            raise AssertionError(f'Media3 sample differs at segment {segment} chunk {chunk}')
        if segment == 0:
            # Without further timestamps, only sync headers provide a duration.
            if previous is not None and 'K' in records[i - 1]['flags']:
                if timestamp - previous != int(base * records[i - 1]['duration'] * 1000000):
                    raise AssertionError(f'Media3 sync duration differs at AU {i - 1}')
                totals.update(media3_sync_intervals=1)
            previous = timestamp
            totals.update(media3_origin_only_aus=1, media3_pts_differences=int(timestamp != time_us))
        elif timestamp != time_us:
            raise AssertionError(f'Media3 carrier timestamp {timestamp} differs from FFprobe {time_us}')
        elif segment == 1:
            totals.update(media3_timed_aus=1)
        elif segment == 3:
            totals.update(media3_resumed_aus=1)
    totals.update(media3_restarts=int(count > 1))


def reference(samples, period, count, delay, fefe):
    """Build complete periods from source AUs, their duration and the requested mode."""
    # IEC 61937-5 AMD1 tables 6 and 7. Periods here are in bytes.
    pc = 0x811 + 256 * (2048, 4096, 8192, 16384, 32768, 65536).index(period)
    control = (1, 2, 4, 8).index(count) * 32 + (8, 4, 2, 1).index(delay)
    logical = bytearray()
    fragments = []
    for sample in samples:
        width, remainder = divmod(len(sample), count)
        start = 0
        for index in range(count):
            size = width + (index < remainder)
            fragment = sample[start:start + size]
            fragments.append(fragment)
            start += size
            # IEC specifies MBControl. The experimental FEFE header follows
            # the chunk offsets in the pinned X88 scanner.
            chunk = struct.pack('>B6xHH', 1, 0xfefe, size) if fefe else b''
            payload = bytes([control + 4 * index]) + chunk + fragment
            if not size or len(payload) > period - 16:
                raise AssertionError('reference fragment outside carrier capacity')
            preamble = struct.pack('>4H', 0xf872, 0x4e1f, pc, len(payload))
            logical.extend((preamble + payload).ljust(period, b'\0'))
    words = array('H', logical)
    words.byteswap()
    return words.tobytes(), fragments


def check_deferred_eof(scanner):
    # A full FEFE period leaves eight bytes of stuffing. Pa/Pb twelve
    # bytes from the end of the audio places four audio bytes on hold.
    chunk = bytes(4056) + b'\xf8\x72\x4e\x1f' + bytes(8)
    wire, _ = reference([chunk], 4096, 1, 2, True)
    # An actual header without its two-byte chunk must not release a
    # spurious Pd-sized read, even if Pa/Pb arrived in separate calls.
    short, _ = reference([bytes(2)], 4096, 1, 2, True)
    for first in (2, 4, 256, 512):
        if stream(scanner, wire, first=first, defer=True) != [(0, chunk)]:
            raise AssertionError(f'lost final FEFE payload after first read of {first}')
        if stream(scanner, short[:20], first=first, defer=True):
            raise AssertionError(f'incomplete FEFE header emitted data after first read of {first}')


def verify_uhd(scanner, result, wire, track, byte_rate, mode, totals, label):
    lanes, count, delay, fefe = mode
    duration = Fraction(track.ticks, track.clock)
    period = int(duration * byte_rate / count)
    expected, fragments = reference(track.samples, period, count, delay, fefe)
    if wire != expected:
        at = next(i for i, (a, b) in enumerate(zip_longest(wire, expected)) if a != b)
        raise AssertionError(f'{label}: carrier differs at byte {at}')
    recovered = sequences(result, len(wire), byte_rate, totals, fefe)
    for i, (row, original) in enumerate(zip_longest(recovered, track.samples)):
        if row != (original, count, delay, i * duration, (i + 1) * duration):
            raise AssertionError(f'{label}: AU {i} data, MBControl or timing differs')
    if not fefe:
        direct = scan(scanner, wire, period, 8)
        totals.update(amlogic_payloads=sum(map(bool, direct)))
        return

    # Feed the actual CLI output unchanged. The pinned scanner runs on
    # individual periods and never sees chunks larger than its input buffer.
    eligible = [i for i, data in enumerate(fragments) if len(data) <= AML_CHUNK_LIMIT]
    if eligible:
        periods = b''.join(wire[i * period:(i + 1) * period] for i in eligible)
        if scan(scanner, periods, period, 8) != tuple(fragments[i] for i in eligible):
            raise AssertionError(f'{label}: Amlogic returned different audio chunks')
    totals.update(amlogic_payloads=len(eligible), amlogic_skipped_chunks=len(fragments) - len(eligible),
                  amlogic_whole_aus=len(eligible) if count == 1 else 0)
    if len(eligible) == len(fragments):
        bursts = stream(scanner, wire)
        if bursts != [(i * period, data) for i, data in enumerate(fragments)]:
            raise AssertionError(f'{label}: continuous Amlogic scan differs')
        totals.update(amlogic_stream_chunks=len(bursts))
        check_frame_split(scanner, wire, lanes, bursts, totals)
        return bursts


def modes_for(name, modes):
    for lanes, count, delay in modes:
        yield lanes, count, delay, False
        if delay:
            yield lanes, count, delay, True
    # A 51,184-byte AU fits a single 65,536-byte period, beyond the HAL
    # input limit. Keep this comparison separate from the paired modes.
    if name == '192000-long':
        yield 2, 1, 2, True


def verify(args, root):
    receiver, scanner = build(args.refs, root, args.cc)
    check_deferred_eof(scanner)
    media3 = build_media3(args.refs, root, args.android_jar) if args.android_jar else None
    mediainfo = None
    if args.mediainfo_lib:
        from transport_mediainfo import MediaInfoReader
        mediainfo = MediaInfoReader(args.mediainfo_lib)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, track, clock, modes in cases(root):
        src = root / f'{name}.es'
        src.write_bytes(b''.join(track.samples))
        timeline = None
        lbr = track.fourcc == b'dtse'
        if (lbr and media3) or ((args.ffprobe or media3 or mediainfo) and track.fourcc in (b'dtsx', b'dtsy')):
            container = root / f'{name}.mp4'
            fragmented = lbr or name in ('ace', '192000-pbr')
            container.write_bytes((movie if lbr else mp4)(pcm_track(), track, fragmented=fragmented,
                                                          fragment_size=2)[0])
            timeline = packets(args.ffprobe or 'ffprobe', container)
        for lanes, count, delay, fefe in modes_for(name, modes):
            suffix = '-fefe' if fefe else ''
            fmt = 'dts-hd' if lanes == 8 else 'dts-hd-2ch'
            options = []
            if delay:
                fmt = 'dts-uhd'
                options = ['--carrier-channels', str(lanes), '--bursts-per-au', str(count),
                           '--delay-factor', str(delay)]
                if fefe:
                    options += ['--uhd-payload', 'fefe']
            dst = root / f'{name}-{lanes}-{count}-{delay}{suffix}.iec'
            info = json.loads(subprocess.check_output([args.tool, 'pack', fmt, src, dst,
                                                       '--chunk-frames', '257', *options]))
            wire = dst.read_bytes()
            rate = clock * 4
            if (info['carrier_channels'], info['carrier_rate_hz']) != (lanes, rate):
                raise AssertionError(f'{dst.name}: carrier clock differs')
            result = BytesIO(subprocess.check_output([receiver, str(lanes), str(rate)], input=wire))
            oversize, native = read_native(result)
            totals = Counter(configs=1, aus=len(track.samples), carrier_bytes=len(wire),
                             native_frames=len(native), native_oversize=oversize)
            if delay:
                byte_rate = 2 * lanes * rate
                mode = lanes, count, delay, fefe
                bursts = verify_uhd(scanner, result, wire, track, byte_rate, mode, totals, dst.name)
                if timeline and bursts:
                    check_packets(bursts, byte_rate, len(wire), count, timeline)
                    totals.update(ffprobe_aus=len(timeline[1]))
                    if media3 and name == 'ace':
                        check_media3(media3, scanner, wire, bursts, byte_rate, count, timeline, totals)
                    if mediainfo and track.fourcc == b'dtsy':
                        check_mediainfo(mediainfo, scanner, wire, bursts, byte_rate, timeline, track.rate, totals)
                if totals['amlogic_skipped_chunks']:
                    suffix += '-large'
            else:
                # Both dedicated receivers handle Type IV profile 0 directly.
                direct = scan(scanner, wire, len(wire) // len(track.samples), 0)
                if native != track.samples or direct != track.samples:
                    raise AssertionError(f'{dst.name}: native ExSS unpacking differs')
                totals.update(amlogic_payloads=len(direct))
                if media3 and lbr:
                    check_media3_lbr(media3, result, native, len(wire), 2 * lanes * rate, timeline, track, totals)
            stats.setdefault(track.fourcc.decode() + suffix, Counter()).update(totals)
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--refs', type=Path, required=True, help='three pinned receiver source files')
    parser.add_argument('--cc', default='cc', help='C11 compiler')
    parser.add_argument('--ffprobe', help='compare the continuous FEFE capture to FFprobe MP4 packets')
    parser.add_argument('--android-jar', type=Path,
                        help='also run Media3 DtsReader with refs/media3/ and FFprobe')
    parser.add_argument('--mediainfo-lib', type=Path,
                        help='load MediaInfoLib 26.12 for Profile 3 streaming checks with FFprobe')
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

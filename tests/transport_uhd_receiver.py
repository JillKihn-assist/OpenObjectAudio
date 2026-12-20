# SPDX-License-Identifier: Apache-2.0
"""Offline Type IV reception with bitstream-decoders and Amlogic. See docs/TRANSPORT_API.md."""
import argparse
from array import array
from collections import Counter
from fractions import Fraction
from hashlib import sha256
from io import BytesIO
from itertools import zip_longest
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from verify_dts_transport import cases


PINS = {
    # bitstream-decoders 0.2.2, 3c562ba23def223131a43e10cbcb7c4a4f504b22, LGPL-3.0-or-later.
    'iec.rs': '40d0f1df4b791d03c1be75c7339520926cfd887af35eefca14b64875730952d5',
    'iec61937.rs': 'cd9ad23fc3c5527768ee88341f8f18b274b6a1618d01a8449c55bd9b63054263',
    # Amlogic X88 Pro HAL, b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c, Apache-2.0.
    'aml_dtsx_dec_api.c': 'ba52a6862e0a76cb73f7eb6e1eb0362a1481383c0eaad768026d51ecc14a940d',
}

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
    # Keep the original notice, constants, byte swap, sync and frame scanners,
    # and the input read block immediately before the vendor codec call.
    src = (root / 'aml_dtsx_dec_api.c').read_bytes().splitlines(keepends=True)
    (root / 'aml_scan.inc').write_bytes(b''.join(src[:15] + src[43:87] + src[302:310] + src[331:634]))
    (root / 'aml_read.inc').write_bytes(b''.join(src[1417:1438]))
    adapter = Path(__file__).resolve().with_suffix('.c')
    subprocess.run([cc, '-std=c11', '-I', root, adapter, '-o', root / 'scanner'], check=True)
    return root / 'receiver', root / 'scanner'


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


def verify_uhd(scanner, result, wire, track, byte_rate, mode, totals, label):
    count, delay, fefe = mode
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
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, track, clock, modes in cases(root):
        src = root / f'{name}.es'
        src.write_bytes(b''.join(track.samples))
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
                verify_uhd(scanner, result, wire, track, 2 * lanes * rate, (count, delay, fefe), totals, dst.name)
                if totals['amlogic_skipped_chunks']:
                    suffix += '-large'
            else:
                # Both dedicated receivers handle Type IV profile 0 directly.
                direct = scan(scanner, wire, len(wire) // len(track.samples), 0)
                if native != track.samples or direct != track.samples:
                    raise AssertionError(f'{dst.name}: native ExSS unpacking differs')
                totals.update(amlogic_payloads=len(direct))
            stats.setdefault(track.fourcc.decode() + suffix, Counter()).update(totals)
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--refs', type=Path, required=True, help='three pinned receiver source files')
    parser.add_argument('--cc', default='cc', help='C11 compiler')
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

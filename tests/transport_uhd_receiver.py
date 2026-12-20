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
from verify_dts_transport import burst, cases


PINS = {
    # bitstream-decoders 0.2.2, 3c562ba23def223131a43e10cbcb7c4a4f504b22, LGPL-3.0-or-later.
    'iec.rs': '40d0f1df4b791d03c1be75c7339520926cfd887af35eefca14b64875730952d5',
    'iec61937.rs': 'cd9ad23fc3c5527768ee88341f8f18b274b6a1618d01a8449c55bd9b63054263',
    # Amlogic X88 Pro HAL, b2a2a4860900a6da96ecdbe98ab12ebb48e0d04c, Apache-2.0.
    'aml_dtsx_dec_api.c': 'ba52a6862e0a76cb73f7eb6e1eb0362a1481383c0eaad768026d51ecc14a940d',
}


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


def sequences(result, wire_bytes, byte_rate, totals):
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


def chunk_control(scanner, wire, period):
    """Test-only Amlogic input. Preserve each MBControl and fragment, add the expected chunk header."""
    wrapped = bytearray(wire)
    fragments = []
    for at in range(0, len(wire), period):
        _, raw = burst(wire, at, 1)
        fragment = raw[1:]
        fragments.append(fragment)
        # Chunk index 1, six unused bytes, audio chunk ID and BE16 length.
        payload = struct.pack('>BB6xHH', raw[0], 1, 0xfefe, len(fragment)) + fragment
        if len(payload) > period - 16:
            raise AssertionError(f'chunk control exceeds period at {at}')
        struct.pack_into('<H', wrapped, at + 6, len(payload))
        words = array('H', payload + bytes(len(payload) % 2))
        words.byteswap()
        wrapped[at + 8:at + 8 + 2 * len(words)] = words.tobytes()
    if scan(scanner, wrapped, period, 8) != tuple(fragments):
        raise AssertionError('Amlogic returned different audio chunks')
    return len(fragments)


def verify(args, root):
    receiver, scanner = build(args.refs, root, args.cc)
    subprocess.run([args.fixture, root], check=True)
    stats = {}
    for name, track, clock, modes in cases(root):
        src = root / f'{name}.es'
        src.write_bytes(b''.join(track.samples))
        totals = stats.setdefault(track.fourcc.decode(), Counter())
        for lanes, count, delay in modes:
            fmt = 'dts-hd' if lanes == 8 else 'dts-hd-2ch'
            options = []
            if delay:
                fmt = 'dts-uhd'
                options = ['--carrier-channels', str(lanes), '--bursts-per-au', str(count),
                           '--delay-factor', str(delay)]
            dst = root / f'{name}-{lanes}-{count}-{delay}.iec'
            info = json.loads(subprocess.check_output([args.tool, 'pack', fmt, src, dst,
                                                       '--chunk-frames', '257', *options]))
            wire = dst.read_bytes()
            rate = clock * 4
            if (info['carrier_channels'], info['carrier_rate_hz']) != (lanes, rate):
                raise AssertionError(f'{dst.name}: carrier clock differs')
            result = BytesIO(subprocess.check_output([receiver, str(lanes), str(rate)], input=wire))
            oversize, native = read_native(result)
            period = len(wire) // (len(track.samples) * count)
            direct = scan(scanner, wire, period, 8 if delay else 0)
            totals.update(configs=1, aus=len(track.samples), carrier_bytes=len(wire),
                          native_frames=len(native), native_oversize=oversize,
                          amlogic_payloads=sum(map(bool, direct)))
            if not delay:
                # Both dedicated receivers handle Type IV profile 0 directly.
                if native != track.samples or direct != track.samples:
                    raise AssertionError(f'{dst.name}: native ExSS unpacking differs')
                continue
            duration = Fraction(track.ticks, track.clock)
            recovered = sequences(result, len(wire), 2 * lanes * rate, totals)
            for i, (row, original) in enumerate(zip_longest(recovered, track.samples)):
                if row != (original, count, delay, i * duration, (i + 1) * duration):
                    raise AssertionError(f'{dst.name}: AU {i} data, MBControl or timing differs')
            matched = chunk_control(scanner, wire, period)
            totals.update(amlogic_control_chunks=matched, amlogic_control_whole_aus=matched if count == 1 else 0)
    print(json.dumps(stats, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('tool', type=Path, help='ooa_streams executable')
    parser.add_argument('fixture', type=Path, help='ooa_dts_host_fixture executable')
    parser.add_argument('--refs', type=Path, required=True, help='three pinned receiver source files')
    parser.add_argument('--cc', default='cc', help='C11 compiler')
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

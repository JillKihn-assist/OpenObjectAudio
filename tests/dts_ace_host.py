# SPDX-License-Identifier: Apache-2.0
"""Feed known AU boundaries and the native worker's coded PCM to a C11 host."""
import argparse
from pathlib import Path
import subprocess
import tempfile

import dts_ace as ace


def check(host, tool, units, channels, rate=48000, prediction='uniform11', *, plain=None, split=False,
          static_ld=False, gain=False, rem=False):
    stream = b''.join(units)
    info, pcm = ace.decode(tool, stream if plain is None else b''.join(plain), prediction=prediction)
    if (info['channels'] != channels or info['sample_rate'] != rate
            or len(pcm) != channels * ace.N * len(units)):
        raise AssertionError(info)
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / 'mix.dtsx'
        reference = Path(tmp) / 'reference.pcm'
        source.write_bytes(stream)
        reference.write_bytes(pcm.tobytes())  # Native floats, interleaved in coded order.
        flags = ['--static-ld'] if static_ld else ['--split-pair'] if split else []
        if gain:
            flags.append('--object-gain')
        if rem:
            flags.append('--rem')
        subprocess.run([host, source, reference, str(channels), str(rate), prediction, *flags,
                        *(str(len(unit)) for unit in units)], check=True)


def trace_predictions(library, units, rows):
    """Attribute each AndroidX model-4 budget to the start of its prediction chain."""
    import ooa
    decoder = ooa.Library(library)
    lanes = [[] for _ in rows[0]['streams']]
    for unit, row in zip(units, rows):
        # Keep each entire full-band payload, including its spare bits.
        # Replace the outer framing only. This sample uses 21 effective
        # bands, 48 kHz and de-emphasis on all five full-band streams.
        offset = len(unit) - row['padding_bytes'] - sum(s['bytes'] for s in row['streams'])
        for lane, stream in zip(lanes, row['streams']):
            size = stream['bytes']
            stereo = stream['channels'] == 2
            header = '1011000' + ('10' if stereo else '0') + '10' if row['sync'] else '0000'
            layout = bytes([1, 0, 8 if stereo else 0]) if row['sync'] else b''
            audio = ace.pack(header + ace.payload_size(size)) + unit[offset:offset + size]
            lane.append(ace.wrap(audio, layout))
            offset += size

    def read(stream, mode):
        with decoder.dts_reader(presentation='native_ace_v1', input_mode='access_unit', ace_prediction=mode) as reader:
            result = []
            for frame in reader.decode(stream):
                with frame:
                    result.append(frame.ace_info())
            if len(result) != len(units):
                raise AssertionError('incomplete ACE stream')
            return result

    for mode in ('uniform11', 'unary21'):
        full = read(units, mode)
        isolated = [read(lane, mode) for lane in lanes]
        origins = [None] * len(lanes)
        chains = {}
        for au, combined in enumerate(full):
            parts = [lane[au] for lane in isolated]
            if (combined.allocation_models != tuple(map(sum, zip(*(p.allocation_models for p in parts))))
                    or combined.over_budget_streams != sum(p.over_budget_streams for p in parts)
                    or combined.max_deficit_bits != max(p.max_deficit_bits for p in parts)):
                raise AssertionError(f'isolated allocation mismatch at AU {au} ({mode})')
            for i, part in enumerate(parts):
                model = part.allocation_models.index(1)
                if model != 4:
                    origins[i] = model
                    continue
                if part.sync_frame:
                    origins[i] = 'sync'
                bucket = chains.setdefault(origins[i], dict(streams=0, over=0, deficit_bits=0))
                bucket['streams'] += 1
                bucket['over'] += part.over_budget_streams
                bucket['deficit_bits'] += part.max_deficit_bits
        print(mode, 'model 4 by reference', chains)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host')
    parser.add_argument('tool')
    parser.add_argument('--androidx', type=Path, help='optional demuxed AndroidX DTS-UHD sample')
    parser.add_argument('--library', type=Path, help='libooa for per-stream AndroidX allocation analysis')
    args = parser.parse_args()

    # Only the first mono AU has spare bytes. The last AU has coding off.
    # Both distinguish the delivered frame's statistics from its lookahead.
    mono = (ace.frame(ace.spectral(False, False) + bytes(40) + b'\x01', False),
            ace.frame(ace.spectral(False, True), False, sync=False),
            ace.frame(ace.spectral(False, False), False),
            ace.frame(b'\x40', False, sync=False))
    check(args.host, args.tool, mono, 1)
    # Compare against the same audio without L&D. Drain the inherited
    # second set in one run and the sync AU clearing it in the other.
    plain = ace.frame(ace.spectral(True, False), True)
    for compat, count in ((True, 4), (False, 5)):
        units = ace.static_frames(compat=compat)[:count]
        reference = [unit if i % 2 else plain for i, unit in enumerate(units)]
        check(args.host, args.tool, units, 2, plain=reference, static_ld=True)
        scaled = ace.static_frames(compat=compat, gains=(0, 54))[:count]
        check(args.host, args.tool, scaled, 2, plain=reference, static_ld=True, gain=True)
    for rate, prediction, delta in ((44100, 'uniform11', '000'), (48000, 'unary21', '001')):
        first = ace.frame(ace.spectral(True, False), True, rate=rate)
        second = ace.frame(ace.spectral(True, True, delta=delta), True, sync=False)
        check(args.host, args.tool, (first, second) * 2, 2, rate, prediction)
    for pairs in (2, 3, 4):
        units = (ace.surround(pairs, False), ace.surround(pairs, True)) * 2
        check(args.host, args.tool, units, 2 + pairs * 2)
        if pairs == 2:
            # Exercise both LFE and full-band history across a snapshot.
            # Compare the 32-bit set ID against the ID-zero reference.
            tagged = tuple(ace.surround(2, prediction, set_code='1' * 32) for prediction in (False, True))
            check(args.host, args.tool, tagged * 2, 6, plain=units)
            scaled = (ace.surround(2, False, gain=0), units[1], ace.surround(2, False, gain=54), units[3])
            check(args.host, args.tool, scaled, 6, plain=units, gain=True)
    for pairs, count in ((0, 2), (1, 6), (3, 10)):
        units = (ace.split_pair(pairs, False), ace.split_pair(pairs, True)) * 2
        check(args.host, args.tool, units, count, split=True)
    baseline = tuple(ace.surround(2, bool(i % 2)) for i in range(5))
    check(args.host, args.tool, ace.rem_frames(), 6, rem=True, plain=baseline)
    check(args.host, args.tool, tuple(ace.mixed_groups()), 9)
    check(args.host, args.tool, tuple(ace.pair_switches()), 10)
    if args.androidx:
        data = ace.read_androidx(args.androidx)
        rows = ace.inspect(args.tool, data)
        if len(rows) != 234 or [i for i, row in enumerate(rows) if row['sync']] != [0, 93, 187]:
            raise ValueError('expected the demuxed AndroidX DTS-UHD sample')
        units = [data[r['offset']:r['offset'] + r['bytes']] for r in rows]
        check(args.host, args.tool, units, 10)
        if args.library:
            trace_predictions(args.library, units, rows)


if __name__ == '__main__':
    main()

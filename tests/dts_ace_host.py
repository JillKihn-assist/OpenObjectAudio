# SPDX-License-Identifier: Apache-2.0
"""Check C11 and Python hosts against known AU boundaries and the worker's coded PCM."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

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
    return pcm


def check_source_order(library, units, pcm, hints, coded, declared):
    """Compare every plane, including the delayed final AU, in the promised output order."""
    channels = len(coded)
    mask = sum(1 << i for i, role in enumerate(coded) if role is not None)
    partial = None in coded
    indices = range(channels) if partial else [coded.index(role) for role in declared]
    count = 0
    with library.dts_reader(presentation='native_ace_v1', input_mode='access_unit',
                            ace_source_order=iter(hints)) as reader:
        for frame in reader.decode(units):
            with frame:
                info, scene = frame.ace_info(), frame.copy()
                if (info.binding != ('partial' if partial else 'external') or info.coded_known_mask != mask
                        or info.coded_roles != coded or tuple(s.role for s in info.declared) != declared):
                    raise AssertionError((count, info))
                beds = tuple(element.speakers for element in scene.elements)
                if (scene.binding_unresolved != partial or bool(frame.info().scene_bound) == partial
                        or beds != (() if partial else (info.declared,))):
                    raise AssertionError((count, scene))
                start = count * channels * ace.N
                if scene.planes != tuple(pcm[start + i:start + channels * ace.N:channels] for i in indices):
                    raise AssertionError(f'ACE plane order mismatch at AU {count}: {hints}')
                count += 1
    if count != len(units):
        raise AssertionError(f'expected {len(units)} ACE frames, got {count}')


def check_hints(library, units, pcm):
    import ooa
    # Coded LFE, C, Ls/Rs, L/R. Only Rs is supplied for the partial-order request.
    declared = (2, 0, 1, 4, 5, 3)
    order = (3, 2, 4, 5, 0, 1)
    hints = (None, None, None, 5, None, None)
    feature = 'dts_native_ace_partial_order'
    check_source_order(library, units, pcm, order, order, declared)
    with patch.object(library, 'abi', (1, 94)):
        try:
            with library.dts_reader(presentation='native_ace_v1', ace_source_order=hints):
                raise AssertionError('partial ACE source order accepted on ABI 1.94')
        except ooa.CapabilityError as error:
            if error.feature != feature:
                raise
    if library.capability_report()[feature] != (library.abi >= (1, 95)):
        raise AssertionError(library.abi)
    if library.abi < (1, 95):
        return
    check_source_order(library, units, pcm, hints, order, declared)
    # The two distinct roles belong to different stereo pairs.
    with library.dts_reader(presentation='native_ace_v1', input_mode='access_unit',
                            ace_source_order=(None, None, 4, 1, None, None)) as reader:
        try:
            reader.push(units[0])
        except ooa.Error as error:
            if error.status_name != 'binding_unresolved' or error.diagnostic['stage'] != 'binding':
                raise
        else:
            raise AssertionError('conflicting stereo assignment accepted')


def trace_predictions(decoder, units, rows):
    """Attribute each AndroidX model-4 budget to the start of its prediction chain."""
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
    parser.add_argument('--library', type=Path, help='libooa for Python host and AndroidX allocation checks')
    parser.add_argument('--python-dir', type=Path)
    args = parser.parse_args()
    library = None
    if args.library:
        from python_wrapper_tests import preload_sanitizer
        preload_sanitizer(str(args.library))
        if args.python_dir:
            sys.path.insert(0, str(args.python_dir))
        import ooa
        library = ooa.Library(args.library)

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
        pcm = check(args.host, args.tool, units, 2 + pairs * 2)
        if pairs == 2:
            if library:
                check_hints(library, units, pcm)
            # Exercise both LFE and full-band history across a snapshot.
            # Compare the 32-bit set ID against the ID-zero reference.
            tagged = tuple(ace.surround(2, prediction, set_code='1' * 32) for prediction in (False, True))
            check(args.host, args.tool, tagged * 2, 6, plain=units)
            scaled = (ace.surround(2, False, gain=0), units[1], ace.surround(2, False, gain=54), units[3])
            check(args.host, args.tool, scaled, 6, plain=units, gain=True)
        elif pairs == 4 and library and library.can_decode_dts_native_ace_partial_order():
            # One top rear hint determines its partner. Three pairs remain ambiguous.
            check_source_order(library, units, pcm, (None, None, 16) + (None,) * 7,
                               (3, 2, 16, 17) + (None,) * 6, (2, 0, 1, 4, 5, 3, 10, 11, 16, 17))
    for pairs, count in ((0, 2), (1, 6), (3, 10)):
        units = (ace.split_pair(pairs, False), ace.split_pair(pairs, True)) * 2
        pcm = check(args.host, args.tool, units, count, split=True)
        if pairs == 1 and library and library.can_decode_dts_native_ace_partial_order():
            # Rs in a mono slot rules out the surround pair for the sole stereo stream.
            check_source_order(library, units, pcm, (None, 5, 2, None, None, None),
                               (3, 5, 2, 4, 0, 1), (2, 0, 1, 4, 5, 3))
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
        if library:
            trace_predictions(library, units, rows)


if __name__ == '__main__':
    main()

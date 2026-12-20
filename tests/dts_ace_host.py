# SPDX-License-Identifier: Apache-2.0
"""Feed known AU boundaries and the native worker's coded PCM to a C11 host."""
import argparse
from pathlib import Path
import subprocess
import tempfile

import dts_ace as ace


def check(host, tool, units, channels, rate=48000, prediction='uniform11', *, plain=None, split=False):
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
        flags = ['--static-ld'] if plain is not None else ['--split-pair'] if split else []
        subprocess.run([host, source, reference, str(channels), str(rate), prediction, *flags,
                        *(str(len(unit)) for unit in units)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('host')
    parser.add_argument('tool')
    parser.add_argument('--androidx', type=Path, help='optional demuxed AndroidX DTS-UHD sample')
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
        check(args.host, args.tool, units, 2,
              plain=[unit if i % 2 else plain for i, unit in enumerate(units)])
    for rate, prediction, delta in ((44100, 'uniform11', '000'), (48000, 'unary21', '001')):
        first = ace.frame(ace.spectral(True, False), True, rate=rate)
        second = ace.frame(ace.spectral(True, True, delta=delta), True, sync=False)
        check(args.host, args.tool, (first, second) * 2, 2, rate, prediction)
    for pairs in (2, 3, 4):
        units = (ace.surround(pairs, False), ace.surround(pairs, True)) * 2
        check(args.host, args.tool, units, 2 + pairs * 2)
    for pairs, count in ((0, 2), (1, 6), (3, 10)):
        units = (ace.split_pair(pairs, False), ace.split_pair(pairs, True)) * 2
        check(args.host, args.tool, units, count, split=True)
    check(args.host, args.tool, tuple(ace.mixed_groups()), 9)
    if args.androidx:
        data = args.androidx.read_bytes()
        rows = ace.inspect(args.tool, data)
        if len(rows) != 234 or [i for i, row in enumerate(rows) if row['sync']] != [0, 93, 187]:
            raise ValueError('expected the demuxed AndroidX DTS-UHD sample')
        units = [data[r['offset']:r['offset'] + r['bytes']] for r in rows]
        check(args.host, args.tool, units, 10)


if __name__ == '__main__':
    main()

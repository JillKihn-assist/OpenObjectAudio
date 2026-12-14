# SPDX-License-Identifier: Apache-2.0
"""Finalized single-track mlpa fragments over a self-authored TrueHD programme."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from cli_tests import box, full, words
from truehd_containers import access_units, mp4
from truehd_render import FRAME_BYTES_51, timeline


def initialization(data):
    """Reuse the mlpa description and leave sample tables for the fragments."""
    out = bytearray()
    while data:
        size, kind = struct.unpack_from('>I4s', data)
        body, data = data[8:size], data[size:]
        if kind in (b'mdat', b'stss'):
            continue
        if kind in (b'moov', b'trak', b'mdia', b'minf', b'stbl'):
            body = initialization(body)
            if kind == b'moov':
                body += box('mvex', full('trex', words(1, 1, 0, 0, 0)))
        elif kind == b'mdhd':
            body = words(0, 0, 0, 48000, 0, 0)
        elif kind in (b'stts', b'stsc', b'stco'):
            body = words(0, 0)
        elif kind == b'stsz':
            body = words(0, 0, 0)
        out.extend(box(kind.decode(), body))
    return bytes(out)


def fragment(number, start, units):
    head = full('mfhd', words(number))
    track = box('tfhd', words(0x020038, 1, 40, len(units[0]), 0x01010000))
    clock = box('tfdt', words(1 << 24, 0, start))

    def moof(offset):
        run = box('trun', words(0x201, len(units), offset, *map(len, units)))
        return box('moof', head + box('traf', track + clock + run))

    return moof(len(moof(0)) + 8) + box('mdat', b''.join(units))


def index(entries):
    rows = b''.join(struct.pack('>QQBBB', start, offset, 1, 1, 1) for start, offset in entries)
    table = box('tfra', words(1 << 24, 1, 0, len(entries)) + rows)
    return box('mfra', table + full('mfro', words(8 + len(table) + 16)))


class FragmentedTruehd(unittest.TestCase):
    def setUp(self):
        self.raw = timeline()
        units = access_units(self.raw)
        self.init = initialization(mp4((units, 48000, 0, 0)))
        self.parts = [fragment(i + 1, 120 * i, units[3*i:3*i+3]) for i in range(3)]
        self.entries = [(120 * i, len(self.init) + sum(map(len, self.parts[:i]))) for i in range(3)]
        self.body = self.init + b''.join(self.parts)
        self.end = index(self.entries)

    def run_tool(self, command, data, *options, valid=True):
        with tempfile.TemporaryDirectory() as root:
            source, output = Path(root) / 'input', Path(root) / 'output'
            source.write_bytes(data)
            result = subprocess.run([*command, *options, source, output], capture_output=True)
            self.assertEqual(result.returncode, 0 if valid else 1, result.stderr)
            if valid:
                return output.read_bytes()
            self.assertFalse(output.exists())

    def test_continuous_fragments(self):
        for command, stride in ((self.decode, 9), (self.render, FRAME_BYTES_51)):
            expected = self.run_tool(command, self.raw)
            self.assertEqual(len(expected), 353 * stride)
            data = self.body + self.end
            self.assertEqual(self.run_tool(command, data), expected)
            # Both transitions occur between minor AUs, before the terminal padding.
            excerpt = self.run_tool(command, data, '--start-sample', '117', '--frames', '126')
            self.assertEqual(excerpt, expected[117*stride:243*stride])

    def test_incomplete_or_inconsistent_fragments(self):
        first, middle, last = self.parts
        units = access_units(self.raw)[3:6]
        wrong_clock = fragment(2, 121, units)
        wrong_sequence = fragment(4, 120, units)
        bad_offset = self.entries.copy()
        bad_offset[1] = (120, bad_offset[1][1] + 1)
        # A sample table can expose a clean set of AUs while leaving
        # extra bytes at the end of the final mdat.
        extra = bytearray(last + b'\0')
        size_at = extra.index(b'mdat') - 4
        struct.pack_into('>I', extra, size_at, len(extra) - size_at)
        cases = {
            'no index': self.body,
            'missing first': self.init + middle + last + self.end,
            'missing middle': self.init + first + last + self.end,
            'missing tail': self.init + first + middle + self.end,
            'short final payload': self.body[:-1] + self.end,
            'unindexed payload': self.init + first + middle + extra + self.end,
            'sequence': self.init + first + wrong_sequence + last + self.end,
            'decode time': self.init + first + wrong_clock + last + self.end,
            'index position': self.body + index(bad_offset),
        }
        for name, data in cases.items():
            with self.subTest(name=name):
                self.run_tool(self.decode, data, '--frames', '1', valid=False)


if __name__ == '__main__':
    FragmentedTruehd.render = [sys.argv.pop(1), '--target', '5.1']
    FragmentedTruehd.decode = [sys.argv.pop(1), '--presentation', '3']
    unittest.main()

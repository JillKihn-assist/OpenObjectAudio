#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild the 48 kHz MPEG-H FD tables from the pinned local libxaac source tree."""
import argparse
from bisect import bisect_left
import json
from pathlib import Path
import re

from extract_etsi_tables import checked

ROOT = Path(__file__).resolve().parents[1] / "third_party/mpegh-aac"
PIN = json.loads((ROOT / "pinned.json").read_bytes())


def integers(source, symbol, *, hexadecimal=False):
    # Both the pinned ROM and the generated header use integer initializers.
    # For ari_hash_m take the literal before "UL >> 8", including its low byte.
    body = source.split(symbol + "[", 1)[1].split("{", 1)[1].split("};", 1)[0]
    pattern = r"0x[0-9a-fA-F]+" if hexadecimal else r"[0-9]+"
    return [int(x, 0) for x in re.findall(pattern, body)]


def model_ranges(rom):
    """Convert exact states and intervening defaults to inclusive run ends."""
    keys = integers(rom, "iusace_ari_hash_m", hexadecimal=True)
    exact = integers(rom, "iusace_ari_hash_m_lsb", hexadecimal=True)
    fallback = integers(rom, "iusace_ari_lookup_m", hexadecimal=True)
    if [key & 255 for key in keys] != exact:
        raise ValueError("arithmetic key and exact model disagree")

    # The 17-bit spectral context plus 3 escape-level bits can address
    # 2^20 states. The source's final sentinel lies beyond this domain.
    limit = (1 << 20) - 1
    runs = []

    def append(end, row):
        if runs and runs[-1] & 255 == row:
            runs.pop()
        runs.append((end << 8) | row)

    start = 0
    for key, row in zip(keys, fallback):
        state = key >> 8
        if start < state:
            append(min(limit, state - 1), row)
        if state > limit:
            break
        append(state, key & 255)
        start = state + 1
    return runs


def emit(files):
    bands = files["encoder/iusace_psy_rom.c"].decode("ascii")
    huffman = files["encoder/ixheaace_huffman_rom.c"].decode("ascii")
    rom = files["encoder/iusace_rom.c"].decode("ascii")
    scales = integers(huffman, "iusace_huffman_code_table")
    lines = [rom[:rom.index("*/") + 2],
             f"// {PIN['repository']}/tree/{PIN['commit']}/encoder",
             "// Modified by OpenObjectAudio: 48 kHz bands with origin, split VLC",
             "// columns and inclusive context ranges. See tools/extract_mpegh_aac.py.",
             "#pragma once", "#include <cstdint>", "", "namespace ooa::mpegh::aac {"]

    def array(symbol, bits, values, columns, *, matrix=False, hexadecimal=False):
        shape = f"[][{columns}]" if matrix else "[]"
        lines.append(f"constexpr std::uint{bits}_t {symbol}{shape} = {{")
        for i in range(0, len(values), columns):
            items = values[i:i + columns]
            row = ", ".join(f"0x{x:08x}" if hexadecimal else str(x) for x in items)
            lines.append("    " + ("{" + row + "}" if matrix else row) + ",")
        lines.extend(["};", ""])

    array("long_offsets", 16, [0] + integers(bands, "iusace_sfb_48_1024"), 12)
    array("short_offsets", 16, [0] + integers(bands, "iusace_sfb_48_128"), 15)
    array("scalefactor_bits", 8, scales[::2], 20)
    array("scalefactor_code", 32, scales[1::2], 12)
    lines.append("// High bits: last context in the run. Low byte: MSB probability model.")
    array("ranges", 32, model_ranges(rom), 8, hexadecimal=True)
    array("msb", 16, integers(rom, "iusace_ari_cf_m"), 17, matrix=True)
    array("lsb", 16, integers(rom, "iusace_ari_cf_r"), 4, matrix=True)
    lines.extend(["} // namespace ooa::mpegh::aac", ""])
    return "\n".join(lines).encode("utf-8")


def extract(source, output):
    files = {name: checked((source / name).read_bytes(), digest, name)
             for name, digest in PIN["source_sha256"].items()}
    header = checked(emit(files), PIN["header_sha256"], PIN["header"])
    output.mkdir(parents=True, exist_ok=True)
    (output / PIN["header"]).write_bytes(header)
    for name in ("LICENSE", "NOTICE"):
        (output / name).write_bytes(files[name])


class Tables:
    """The same band edges, VLCs and probability models as the native decoder."""

    def __init__(self):
        path = ROOT / PIN["header"]
        data = checked(path.read_bytes(), PIN["header_sha256"], path).decode("ascii")
        self.long_offsets = integers(data, "long_offsets")
        self.short_offsets = integers(data, "short_offsets")
        self.ranges = integers(data, "ranges", hexadecimal=True)
        self.msb = integers(data, "msb")
        self.lsb = integers(data, "lsb")
        codes = zip(integers(data, "scalefactor_code"), integers(data, "scalefactor_bits"))
        self.scale_code = {i - 60: f"{code:0{width}b}" for i, (code, width) in enumerate(codes)}
        self.scale_delta = {word: value for value, word in self.scale_code.items()}

    def model(self, context):
        row = self.ranges[bisect_left(self.ranges, context << 8)] & 255
        return self.msb[17 * row:17 * (row + 1)]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="root of libxaac at " + PIN["commit"])
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.source, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")

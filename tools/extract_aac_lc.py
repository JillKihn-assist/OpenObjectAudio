#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild the AAC-LC spectral and filter tables from a pinned libxaac source tree."""
import argparse
from itertools import accumulate
import json
from pathlib import Path
import re

from extract_etsi_tables import checked

ROOT = Path(__file__).resolve().parents[1] / "third_party/aac-lc"
PIN = json.loads((ROOT / "pinned.json").read_bytes())


def spectral(rom):
    def values(symbol):
        body = rom.split(f"/*huff_{symbol}*/", 1)[1].split("/*", 1)[0]
        return [int(x, 16) for x in re.findall(r"0x[\da-fA-F]+", body)]

    # Each of the first five length arrays packs two books per 16-bit word.
    lengths = []
    for i in range(1, 11, 2):
        pair = values(f"ltab{i}_{i + 1}")
        lengths.extend(([x >> 8 for x in pair], [x & 255 for x in pair]))
    lengths.append(values("ltab11"))
    for i, bits in enumerate(lengths, 1):
        codes = values(f"ctab{i}")
        if len(codes) != len(bits):
            raise ValueError(f"codebook {i}: mismatched code and length counts")
        yield list(zip(codes, bits))


def bands(rom):
    # sfb_info_tab starts each sample rate with the 1024 and 128 line widths.
    body = rom.split("/*sfb_info_tab*/", 1)[1].split("};", 1)[0]
    widths = {}
    for rate, long, short in re.findall(r"\{\s*(\d+),\s*\{([\d,\s]+)\},\s*\{([\d,\s]+)\}", body):
        widths[rate] = [tuple(accumulate(map(int, row.split(",")), initial=0)) for row in (long, short)]
    body = rom.split("ixheaace_enhaacplus_enc_tns_tab =", 1)[1].split("/*", 1)[0]
    limits = {rate: (int(long), int(short))
              for rate, long, short in re.findall(r"\{(\d+), (\d+), (\d+),", body)}
    for rate in limits:
        yield int(rate), widths[rate], *limits[rate]
    # The AAC decoder assigns the 8 kHz tables to samplingFrequencyIndex 12.
    yield 7350, widths["8000"], *limits["8000"]


def emit(rom):
    lines = [rom[:rom.index("*/") + 2],
             f"// {PIN['repository']}/blob/{PIN['commit']}/encoder/ixheaace_rom.c",
             "// Modified by OpenObjectAudio: paired spectral codes and lengths,",
             "// cumulative band offsets and AAC-LC TNS limits. See tools/extract_aac_lc.py.",
             "#pragma once", "#include <cstdint>", "#include <span>", "",
             "namespace ooa::aac::tables {", "",
             "struct Codeword { std::uint32_t code; unsigned bits; };", ""]

    def array(declaration, values, columns):
        lines.append(f"inline constexpr {declaration}[] = {{")
        for start in range(0, len(values), columns):
            lines.append("    " + ", ".join(values[start:start + columns]) + ",")
        lines.extend(["};", ""])

    books = []
    for i, pairs in enumerate(spectral(rom), 1):
        array(f"Codeword hcb{i}", [f"{{0x{code:04x}, {bits}}}" for code, bits in pairs], 7)
        books.append(f"hcb{i}")
    array("std::span<const Codeword> books", books, 11)
    lines += ["constexpr std::span<const Codeword> codebook(unsigned id) {",
              "    return books[id - 1];", "}", ""]

    names = {}
    rates = []
    for rate, edges, long, short in bands(rom):
        for row in edges:
            if row not in names:
                name = f"sfb_{rate}_{row[-1]}"
                names[row] = name
                array(f"std::uint16_t {name}", list(map(str, row)), 14)
        rates.append(f"    {{{names[edges[0]]}, {names[edges[1]]}, {long}, {short}}}, // {rate} Hz")
    lines += ["struct Rate {", "    std::span<const std::uint16_t> long_edges, short_edges;",
              "    unsigned long_tns, short_tns;", "};", "",
              "inline constexpr Rate rates[] = {", *rates, "};", "",
              "constexpr std::span<const std::uint16_t> offsets(unsigned rate_index, bool short_window) {",
              "    return short_window ? rates[rate_index].short_edges : rates[rate_index].long_edges;",
              "}", "", "constexpr unsigned tns_max_bands(unsigned rate_index, bool short_window) {",
              "    return short_window ? rates[rate_index].short_tns : rates[rate_index].long_tns;",
              "}", "", "} // namespace ooa::aac::tables", ""]
    return "\n".join(lines).encode("ascii")


def extract(source, output):
    files = {name: checked((source / name).read_bytes(), digest, name)
             for name, digest in PIN["source_sha256"].items()}
    header = checked(emit(files["encoder/ixheaace_rom.c"].decode("ascii")), PIN["header_sha256"], PIN["header"])
    output.mkdir(parents=True, exist_ok=True)
    (output / PIN["header"]).write_bytes(header)
    for name in ("LICENSE", "NOTICE"):
        (output / name).write_bytes(files[name])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="root of libxaac at " + PIN["commit"])
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.source, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")

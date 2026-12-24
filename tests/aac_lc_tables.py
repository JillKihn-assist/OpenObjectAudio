#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check the compiled AAC-LC tables, optionally against the pinned decoder ROM."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from isf_tables_tests import compile_program

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from extract_aac_lc import PIN, ROOT, extract  # noqa: E402
from extract_etsi_tables import checked  # noqa: E402

PROBE = r"""
#include "aac-lc/tables.hpp"
#include "mpegh-aac/spectral.hpp"
#include <cstdio>
#include <initializer_list>
#include <iterator>

int main() {
    using namespace ooa::aac::tables;
    for (unsigned id = 1; id <= 11; ++id) {
        for (auto word : codebook(id))
            std::printf("%u %u ", static_cast<unsigned>(word.code), word.bits);
        std::puts("");
    }
    namespace shared = ooa::mpegh::aac;
    for (unsigned i = 0; i < std::size(shared::scalefactor_code); ++i)
        std::printf("%u %u ", static_cast<unsigned>(shared::scalefactor_code[i]),
                    static_cast<unsigned>(shared::scalefactor_bits[i]));
    std::puts("");
    for (unsigned rate = 0; rate < 13; ++rate) {
        for (bool short_window : {false, true}) {
            std::printf("%u", tns_max_bands(rate, short_window));
            for (auto edge : offsets(rate, short_window))
                std::printf(" %u", static_cast<unsigned>(edge));
            std::puts("");
        }
    }
}
"""

# Rows are in samplingFrequencyIndex order. Numbers identify decoder width
# tables for the long and short window, then the two AAC-LC TNS ceilings.
RATES = [
    (96, 96, 31, 9), (96, 96, 31, 9), (64, 96, 34, 10),
    (48, 48, 40, 14), (48, 48, 42, 14), (32, 48, 51, 14),
    (24, 24, 46, 14), (24, 24, 46, 14),
    (16, 16, 42, 14), (16, 16, 42, 14), (16, 16, 42, 14),
    (8, 8, 39, 14), (8, 8, 39, 14),
]


def check_book(name, row, count, decoder):
    if len(row) != 2 * count:
        raise ValueError(f"{name}: expected {count} symbols")
    # Each codeword covers an interval of all possible continuations to
    # maximum length. A complete prefix code tiles this interval exactly.
    depth = max(row[1::2])
    cursor = 0
    packed = [depth]
    starts = [(code << (depth - bits), bits, index)
              for index, (code, bits) in enumerate(zip(row[::2], row[1::2]))]
    for start, bits, index in sorted(starts):
        if not bits or start != cursor:
            raise ValueError(f"{name}: prefix overlap or gap at symbol {index}")
        cursor += 1 << (depth - bits)
        packed.append((index << 5) | bits)
    if cursor != 1 << depth:
        raise ValueError(f"{name}: incomplete codebook")
    if decoder:
        # libxaac's decoder stores symbols in bitstream order with lengths
        # in the low 5 bits, independently of the encoder's tuple order.
        body = decoder.split(name + "\n", 1)[1].split("}", 1)[0]
        if packed != [int(x, 16) for x in re.findall(r"0x[\da-fA-F]+", body)]:
            raise ValueError(f"{name}: different symbols or lengths in decoder ROM")


def check_bands(rows, decoder):
    if decoder:
        body = decoder.split("tns_max_bands_tbl[12][2]", 1)[1].split("\n    },", 1)[0]
        limits = [(int(a), int(b)) for a, b in re.findall(r"\{(\d+), (\d+)\}", body)]
        if [rate[2:] for rate in RATES] != limits + [limits[-1]]:
            raise ValueError("AAC TNS limits differ from decoder ROM")
    for index, (long, short, long_tns, short_tns) in enumerate(RATES):
        for lines, table, limit in ((1024, long, long_tns), (128, short, short_tns)):
            tns, *edges = next(rows)
            widths = [b - a for a, b in zip(edges, edges[1:])]
            if (edges[0] or edges[-1] != lines or any(w <= 0 or w % 4 for w in widths)
                    or tns != limit or tns > len(widths)):
                raise ValueError(f"index {index}, {lines} lines: invalid band grid or TNS limit")
            if decoder:
                name = f"ixheaacd_sfb_{table}_{lines}"
                body = decoder.split(name + "[", 1)[1].split("{", 1)[1].split("}", 1)[0]
                if widths + [-1] != list(map(int, body.split(","))):
                    raise ValueError(f"{name}: different widths in decoder ROM")


def verify(args, work):
    decoder = None
    if args.source:
        extract(args.source, work)
        path = "decoder/ixheaacd_aac_rom.c"
        decoder = checked((args.source / path).read_bytes(), PIN["verification_sha256"][path], path).decode("ascii")
    for name in (PIN["header"], "LICENSE", "NOTICE"):
        digest = PIN["header_sha256"] if name == PIN["header"] else PIN["source_sha256"][name]
        checked((ROOT / name).read_bytes(), digest, name)
    source = work / "probe.cpp"
    binary = work / ("probe.exe" if os.name == "nt" else "probe")
    source.write_text(PROBE, encoding="ascii")
    compile_program(args.cxx, source, binary, cpp=True, includes=[ROOT.parent], sanitizers=args.sanitizers)
    rows = (list(map(int, line.split())) for line in subprocess.check_output([binary]).splitlines())
    sizes = [3**4] * 4 + [9**2] * 2 + [8**2] * 2 + [13**2] * 2 + [17**2]
    for i, count in enumerate(sizes, 1):
        check_book(f"// inp_hf{i}", next(rows), count, decoder)
    check_book("// UWORD16 huffman_code_book_scl[122];", next(rows), 121, decoder)
    check_bands(rows, decoder)
    print(f"{sum(sizes)} spectral and 121 scalefactor symbols, 26 AAC-LC band grids and TNS limits verified")
    if decoder:
        print("Pinned encoder tables reproduced and all symbols, widths and limits matched the decoder ROM")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, nargs="?", help="root of libxaac at " + PIN["commit"])
    parser.add_argument("--cxx", default="c++")
    parser.add_argument("--sanitizers", action="store_true")
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

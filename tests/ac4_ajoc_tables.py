#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify A-JOC codewords, QMF window and decorrelators against the ETSI C arrays and PDF."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile

from ac4_asf_tables import ROOT, check_tables, checked_source

WINDOW_CHECK = r"""
    static_assert(std::size(qwin) == std::size(QWIN));
    for (unsigned i = 0; i < std::size(QWIN); ++i) {
        if (std::bit_cast<std::uint32_t>(qwin[i]) != std::bit_cast<std::uint32_t>(QWIN[i])) {
            std::fprintf(stderr, "AC-4 window differs at coefficient %u\n", i);
            return 1;
        }
    }
"""


def filter_checks(pdf, pin):
    data = pdf.read_bytes()
    if hashlib.sha256(data).hexdigest() != pin["archive_sha256"]:
        raise ValueError(f"expected the pinned {pin['standard']} PDF")
    # Read the original PDF token stream in print order, independently of
    # the extractor's layout parser and C++ decimal-to-double conversion.
    pages = subprocess.check_output(
        ["pdftotext", "-f", "235", "-l", "236", "-raw", "-enc", "UTF-8", "-", "-"], input=data)
    tokens = pages.decode("utf-8").split()
    for region, length in enumerate((8, 5, 3)):
        table = f"decorr_k{region}"
        yield f"static_assert(std::size({table}) == 3 && std::size({table}[0]) == {length});"
        start = tokens.index("D2", tokens.index(f"{199 + region}:")) + 1
        for i in range(length):
            index, *row = tokens[start + 4*i:start + 4*i + 4]
            if int(index) != i or len(row) != 3:
                raise ValueError(f"expected three filter coefficients at {table} row {i}")
            for d, decimal in enumerate(row):
                value = float(decimal.replace(",", ".")).hex()
                yield f"static_assert({table}[{d}][{i}] == {value});"


def verify(args, work):
    pin = json.loads((ROOT / "third_party/etsi/ac4-ajoc-pinned.json").read_text("utf-8"))
    part1 = checked_source(args.part1, pin["part1"])
    part2 = checked_source(args.part2, pin["part2"])
    window = part1[part1.index("/* Annex D.3 QWIN"):]
    ajoc = part2[:part2.index("const int AJCC_HCB")]
    # Annex A.1.1 orders the tables by matrix, parameter, then quantization step.
    names = [f"AJOC_HCB_{matrix}_{step}_{parameter}" for matrix in ("DRY", "WET")
             for parameter in ("F0", "DF", "DT") for step in ("COARSE", "FINE")]
    declarations = ["#include <bit>", window, ajoc, *filter_checks(args.part1_pdf, pin["part1_pdf"])]
    check_tables(args, work, "ajoc", names, declarations, WINDOW_CHECK)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("part1", type=Path)
    parser.add_argument("part2", type=Path)
    parser.add_argument("generated", type=Path)
    parser.add_argument("--part1-pdf", type=Path, required=True)
    parser.add_argument("--cxx", default="c++")
    parser.add_argument("--sanitizers", action="store_true")
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

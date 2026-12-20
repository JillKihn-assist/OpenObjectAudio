#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract AC-4 QWIN, A-JOC Huffman trees and decorrelator filters from pinned local ETSI files."""
import argparse
import json
from pathlib import Path
import re
import subprocess

from extract_ac4_asf import array_literals, huffman_tables, read_attachment, write_tables
from extract_etsi_tables import checked

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/ac4-ajoc-pinned.json").read_text("utf-8"))
BOOKS = (
    ("AJOC_HCB_DRY_COARSE_F0", 51), ("AJOC_HCB_DRY_FINE_F0", 101),
    ("AJOC_HCB_DRY_COARSE_DF", 51), ("AJOC_HCB_DRY_FINE_DF", 101),
    ("AJOC_HCB_DRY_COARSE_DT", 101), ("AJOC_HCB_DRY_FINE_DT", 201),
    ("AJOC_HCB_WET_COARSE_F0", 21), ("AJOC_HCB_WET_FINE_F0", 41),
    ("AJOC_HCB_WET_COARSE_DF", 21), ("AJOC_HCB_WET_FINE_DF", 41),
    ("AJOC_HCB_WET_COARSE_DT", 41), ("AJOC_HCB_WET_FINE_DT", 81),
)


def decorrelators(pdf):
    data = checked(pdf.read_bytes(), PIN["part1_pdf"]["archive_sha256"], pdf)
    pages = subprocess.check_output(
        ["pdftotext", "-f", "235", "-l", "236", "-layout", "-enc", "UTF-8", "-", "-"], input=data)
    text = pages.decode("utf-8")
    # Tables 199..201 print a[i] with one column per filter D0, D1, D2.
    for region, size in enumerate((8, 5, 3)):
        number = 199 + region
        body = text.partition(f"Table {number}:")[2].partition("Table ")[0]
        rows = re.findall(r"^\s*(\d+)\s+(-?\d,\d{4})\s+(-?\d,\d{4})\s+(-?\d,\d{4})\s*$", body, re.M)
        if [int(row[0]) for row in rows] != list(range(size)):
            raise ValueError(f"Table {number}: expected {size} indexed rows")
        yield f"inline constexpr double decorr_k{region}[3][{size}]{{"
        for column in (1, 2, 3):
            yield "    {" + ", ".join(row[column].replace(",", ".") for row in rows) + "},"
        yield "};"


def emit(part1, part2, pdf):
    lines = [f"// {part['standard']}, {part['reference']}." for part in (PIN["part1"], PIN["part1_pdf"], PIN["part2"])]
    lines += [f"// {PIN['part1']['notice']} See ooa-ac4-ajoc.json.",
              "#pragma once", "#include <cstdint>", "", "namespace ooa::ac4::ajoc {",
              "// Roots: 0..5 dry, 6..11 wet. Each group has F0, DF and DT pairs (coarse, fine).",
              *huffman_tables(part2, BOOKS), *decorrelators(pdf)]
    # Make the C table's double-to-float conversion explicit for C++ compilers.
    values = [f"float({v})" for v in array_literals(part1, "float", "QWIN", 640)]
    lines.append("inline constexpr float qwin[640]{")
    for i in range(0, len(values), 4):
        lines.append("    " + ", ".join(values[i:i + 4]) + ",")
    lines += ["};", "} // namespace ooa::ac4::ajoc", ""]
    return "\n".join(lines).encode("ascii")


def extract(part1, part2, output, pdf):
    data = emit(read_attachment(part1, PIN["part1"]), read_attachment(part2, PIN["part2"]), pdf)
    write_tables(output, PIN, "ooa_ac4_ajoc.hpp", data, "ooa-ac4-ajoc.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("part1", type=Path)
    parser.add_argument("part2", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--part1-pdf", type=Path, required=True, help="TS 103 190-1 V1.4.1 PDF (requires pdftotext)")
    args = parser.parse_args()
    try:
        extract(args.part1, args.part2, args.output, args.part1_pdf)
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")

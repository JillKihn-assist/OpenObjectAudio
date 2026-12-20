#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract AC-4 QWIN and A-JOC dry matrix Huffman trees from two pinned ETSI ZIPs."""
import argparse
import json
from pathlib import Path

from extract_ac4_asf import array_literals, huffman_tables, read_attachment, write_tables

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/ac4-ajoc-pinned.json").read_text("utf-8"))
BOOKS = (
    ("AJOC_HCB_DRY_COARSE_F0", 51), ("AJOC_HCB_DRY_FINE_F0", 101),
    ("AJOC_HCB_DRY_COARSE_DF", 51), ("AJOC_HCB_DRY_FINE_DF", 101),
    ("AJOC_HCB_DRY_COARSE_DT", 101), ("AJOC_HCB_DRY_FINE_DT", 201),
)


def emit(part1, part2):
    lines = [f"// {part['standard']}, {part['reference']}." for part in (PIN["part1"], PIN["part2"])]
    lines += [f"// {PIN['part1']['notice']} See ooa-ac4-ajoc.json.",
              "#pragma once", "#include <cstdint>", "", "namespace ooa::ac4::ajoc {",
              "// Roots: 0..1 F0, 2..3 DF, 4..5 DT. Each pair is coarse, fine.",
              *huffman_tables(part2, BOOKS)]
    # Make the C table's double-to-float conversion explicit for C++ compilers.
    values = [f"float({v})" for v in array_literals(part1, "float", "QWIN", 640)]
    lines.append("inline constexpr float qwin[640]{")
    for i in range(0, len(values), 4):
        lines.append("    " + ", ".join(values[i:i + 4]) + ",")
    lines += ["};", "} // namespace ooa::ac4::ajoc", ""]
    return "\n".join(lines).encode("ascii")


def extract(part1, part2, output):
    data = emit(read_attachment(part1, PIN["part1"]), read_attachment(part2, PIN["part2"]))
    write_tables(output, PIN, "ooa_ac4_ajoc.hpp", data, "ooa-ac4-ajoc.json")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("part1", type=Path)
    parser.add_argument("part2", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.part1, args.part2, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")

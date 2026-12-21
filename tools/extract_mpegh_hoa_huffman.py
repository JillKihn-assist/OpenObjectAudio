#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build private HOA decoding trees from a pinned local libmpegh ROM file."""
import argparse
import ast
import json
from pathlib import Path

from extract_etsi_tables import checked

PIN = Path(__file__).resolve().parents[1] / "third_party/mpegh-hoa/huffman.json"
HEADER = "ooa_mpegh_hoa_huffman.hpp"


def tree(words):
    # Nonnegative edges point to a node, negative edges encode -(symbol+1).
    nodes = [[None, None]]
    for symbol, width, value in words:
        node = 0
        for shift in range(width - 1, -1, -1):
            bit = (value >> shift) & 1
            if shift == 0:
                nodes[node][bit] = -1 - symbol
            else:
                if nodes[node][bit] is None:
                    nodes[node][bit] = len(nodes)
                    nodes.append([None, None])
                node = nodes[node][bit]
    return "{" + ", ".join(f"{{{a}, {b}}}" for a, b in nodes) + "}"


def emit(source, pin):
    notice = source[:source.index("*/") + 2]
    body = source.split(pin["symbol"], 1)[1].split("=", 1)[1].split(";", 1)[0].strip()
    books = ast.literal_eval(body.replace("{", "[").replace("}", "]"))
    lines = [notice, f"// {pin['source_url']}", "#pragma once", "#include <cstdint>", "",
             "namespace ooa::mpegh {",
             "inline constexpr std::int8_t hoa_huffman[10][5][14][2] = {"]
    for group in books:
        lines.append("    {")
        lines.extend(f"        {tree(words)}," for words in group)
        lines.append("    },")
    lines += ["};", "} // namespace ooa::mpegh", ""]
    return "\n".join(lines).encode("utf-8")


def extract(rom, output):
    pin = json.loads(PIN.read_text("utf-8"))
    source = checked(rom.read_bytes(), pin["source_sha256"], rom).decode("utf-8")
    header = checked(emit(source, pin), pin["header_sha256"], HEADER)
    output.mkdir(parents=True, exist_ok=True)
    path = output / HEADER
    if not path.is_file() or path.read_bytes() != header:
        path.write_bytes(header)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rom", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.rom, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")

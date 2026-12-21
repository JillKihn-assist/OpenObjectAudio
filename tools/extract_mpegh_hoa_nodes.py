#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract MPEG-H HOA directions from a pinned local copy of Fliege's 900.txt."""
import argparse
import json
from pathlib import Path

from extract_etsi_tables import checked

PIN = Path(__file__).resolve().parents[1] / "third_party/mpegh-hoa/pinned.json"
HEADER = "ooa_mpegh_hoa_nodes.hpp"


def emit(source, pin):
    lines = [f"// {pin['project']}: {pin['source_url']}", f"// {pin['notice']}",
             "#pragma once", "#include <array>", "", "namespace ooa::mpegh {",
             "inline constexpr std::array<std::array<double, 3>, 900> hoa_nodes{{"]
    # Keep the original decimal literals and node order. The fourth column is a cubature weight.
    for line in source.splitlines():
        x, y, z, _ = line.split()
        lines.append(f"    {{{x}, {y}, {z}}},")
    lines += ["}};", "} // namespace ooa::mpegh", ""]
    return "\n".join(lines).encode("utf-8")


def extract(nodes, output):
    pin = json.loads(PIN.read_text("utf-8"))
    source = checked(nodes.read_bytes(), pin["source_sha256"], nodes).decode("ascii")
    header = checked(emit(source, pin), pin["header_sha256"], HEADER)
    output.mkdir(parents=True, exist_ok=True)
    path = output / HEADER
    if not path.is_file() or path.read_bytes() != header:
        path.write_bytes(header)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("nodes", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.nodes, args.output)
    except (ValueError, OSError) as error:
        parser.exit(1, f"{error}\n")

#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract the MPEG-H FDP predictor coefficients from a pinned local libmpegh ROM file."""
import argparse
import json
from pathlib import Path
import re

from extract_etsi_tables import checked

PIN = Path(__file__).resolve().parents[1] / "third_party/mpegh-fdp/pinned.json"
HEADER = "ooa_mpegh_fdp.hpp"


def array(source, name, length):
    body = source.split(name + f"[{length}]", 1)[1].split("=", 1)[1].split(";", 1)[0]
    values = [int(x) for x in re.findall(r"-?\d+", re.sub(r"/\*.*?\*/", "", body, flags=re.S))]
    if len(values) != length:
        raise ValueError(f"{name} has {len(values)} entries, expected {length}")
    return values


def formulas(source, prefix):
    # The decoder computes these three tables. Check them against the
    # same ROM so a different pin cannot silently diverge.
    if array(source, prefix + "fdp_exp", 182) != [round(64 * q ** (4 / 3)) for q in range(182)]:
        raise ValueError("fdp_exp differs from 64 * q^(4/3)")
    if array(source, prefix + "fdp_scf", 63) != [round(2 ** ((j + 1) / 4)) for j in range(63)]:
        raise ValueError("fdp_scf differs from 2^((j+1)/4)")
    spacing = [(894 * 512 + (298 - i)) // (2 * (298 - i)) for i in range(256)]
    if array(source, prefix + "harmonic_spacing", 256) != spacing:
        raise ValueError("harmonic spacing differs from (894*512 + v) / (2v)")


def emit(source, pin):
    notice = source[:source.index("*/") + 2]
    prefix = pin["prefix"]
    formulas(source, prefix)
    s1, s2 = array(source, prefix + "fdp_s1", 129), array(source, prefix + "fdp_s2", 129)
    lines = [notice, f"// {pin['source_url']}", "#pragma once", "#include <array>", "#include <cstdint>", "",
             "namespace ooa::mpegh {",
             "// Second-order predictor taps in Q15 for the folded fractional harmonic position.",
             f"inline constexpr std::array<std::int32_t, 129> fdp_s1{{{', '.join(map(str, s1))}}};",
             f"inline constexpr std::array<std::int32_t, 129> fdp_s2{{{', '.join(map(str, s2))}}};",
             "} // namespace ooa::mpegh", ""]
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

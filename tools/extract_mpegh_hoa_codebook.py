#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract local HOA vector dictionaries from the pinned libmpegh ROM."""
import argparse
import json
import math
from pathlib import Path

from extract_etsi_tables import checked

PIN = Path(__file__).resolve().parents[1] / "third_party/mpegh-hoa/codebook.json"
HEADER = "ooa_mpegh_hoa_codebook.hpp"


def emit(source, pin):
    def literals(symbol):
        body = source.split(symbol + "[", 1)[1].split("{", 1)[1].split("}", 1)[0]
        return [word.strip().removesuffix("f") for word in body.split(",") if word.strip()]

    # Keep the decimal entries in the original dictionary order.
    notice = source[:source.index("*/") + 2]
    lines = [notice, f"// {pin['source_url']}", "#pragma once", "", "namespace ooa::mpegh {"]
    azimuth = literals("ia_hoa_cicp_speakerd_azimuths")
    cosine = literals("ia_hoa_cos_cicp_speaker_inclinations")
    lines.append("inline constexpr double hoa_speakers[34][2] = {")
    for a, c in zip(azimuth[:34], cosine):
        # ROM cos(inclination) is sin(elevation) at whole-degree positions.
        elevation = round(math.degrees(math.asin(float(c))))
        lines.append(f"    {{{a}, {elevation}}},")
    lines.append("};")

    def matrix(name, values, columns):
        lines.append(f"inline constexpr double {name}[][{columns}] = {{")
        for i in range(0, len(values), columns):
            lines.append("    {" + ", ".join(values[i:i+columns]) + "},")
        lines.append("};")

    matrix("hoa_weights", literals("ia_hoa_weighting_cdbk_256x8"), 8)
    for n in range(1, 4):
        matrix(f"hoa_virtual_{n}", literals(f"ia_hoa_coded_vec_q_mat_elems_{n}"), (n + 1)**2)
    lines += ["} // namespace ooa::mpegh", ""]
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

#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Extract ACE decoder tables from a local ETSI TS 103 491 V1.2.1 PDF."""
import argparse
import json
from pathlib import Path
import re
import subprocess

from extract_etsi_tables import checked

PIN = json.loads((Path(__file__).resolve().parents[1] / "third_party/etsi/dts-ace-pinned.json").read_text(encoding="utf-8"))
HEADER = "ooa_dts_ace.hpp"
REFERENCE = "Clause 10, Tables 10-4 to 10-6, 10-8 to 10-11 and 10-16 to 10-20"


def rows(text, number, widths):
    # Page breaks occur inside several rows in Tables 10-19 and 10-20.
    body = "\n".join(line.partition("//")[0] for line in text.splitlines()
                     if "ETSI" not in line and line.strip() != "Syntax")
    result = [[item.strip() for item in group.strip().rstrip(",").split(",")]
              for group in re.findall(r"\{([^{}]*)\}", body)]
    if list(map(len, result)) != list(widths):
        raise ValueError(f"Table 10-{number}: invalid dimensions")
    return result


def literal(items):
    return "{" + ", ".join(items) + "}"


def emit(text):
    # Use the final captions, after the list of tables in the front matter.
    parts = re.split(r"Table 10-(\d+):[^\n]*", text.rpartition("Annex A (informative):")[0])
    tables = {int(n): body for n, body in zip(parts[1::2], parts[2::2])}
    header = [f"// {PIN['standard']}, {REFERENCE}. See ooa-dts-ace.json.", f"// {PIN['notice']}",
              "#pragma once", "", "namespace ooa::dts::ace::tables {",
              "struct Bands {",
              "    unsigned boundary[23], size[22];",
              "    double log_size[22], offset[22];",
              "    unsigned alloc_max[22], alloc_min[22];",
              "    double delta[22];",
              "};"]
    for n, rate in ((4, 48000), (5, 44100)):
        bands = rows(tables[n], n, [23] + [22] * 6)
        boundary, sizes = (list(map(int, values)) for values in bands[:2])
        if boundary[0] != 0 or boundary[-1] != 1024 or any(
                b - a != size or size <= 0 for a, b, size in zip(boundary, boundary[1:], sizes)):
            raise ValueError(f"Table 10-{n}: inconsistent MDCT partition")
        header.append(f"inline constexpr Bands bands_{rate}{{")
        header.extend("    " + literal(values) + "," for values in bands)
        header.append("};")
    header.extend(["constexpr const Bands& bands(unsigned rate) noexcept {",
                   "    return rate == 44100 ? bands_44100 : bands_48000;", "}"])

    def matrix(n, declaration, widths):
        data = rows(tables[n], n, widths)
        if n == 19:
            # Only the negative half and midpoint are printed. The decoder
            # mirrors the positive half about the zero at index level / 2.
            for i, row in enumerate(data, 1):
                values = list(map(int, row))
                if values[0] != -32767 or values[-1] != 0 or values != sorted(values):
                    raise ValueError(f"Table 10-19: inconsistent beta row for level {2 * i}")
        header.append(f"inline constexpr {declaration}{{")
        if len(data) == 1:
            values = data[0]
            for i in range(0, len(values), 6):
                header.append("    " + ", ".join(values[i:i + 6]) + ",")
        else:
            header.extend("    " + literal(row) + "," for row in data)
        header.append("};")

    matrix(6, "double lts[29][3]", [3] * 29)
    params = rows(tables[8], 8, [3] * 4 + [22] * 4)
    lookup = {"&golomb_params_" + "_".join(p): literal(p) for p in params[:4]}
    header += ["struct Golomb { unsigned alpha, k, limit; };",
               "inline constexpr Golomb golomb[2][2][22]{"]
    for pair in (params[4:6], params[6:8]):
        header.append("    {")
        for band in pair:
            header.append("        " + literal(lookup[p] for p in band) + ",")
        header.append("    },")
    header.append("};")
    matrix(9, "double f_predictor[2][22]", [22, 22])
    matrix(10, "double b_predictor[2][22]", [22, 22])
    matrix(11, "double boost[22]", [22])
    matrix(16, "unsigned max_bits[207]", [207])
    matrix(17, "unsigned max_k[208]", [208])
    matrix(18, "unsigned k_estimation[207][2]", [2] * 207)
    matrix(19, "int beta[128][129]", range(2, 130))
    matrix(20, "double lfe[512]", [512])
    header += ["} // namespace ooa::dts::ace::tables", ""]
    return "\n".join(header).encode("ascii")


def extract(pdf, output):
    data = checked(pdf.read_bytes(), PIN["pdf_sha256"], pdf)
    text = subprocess.check_output(["pdftotext", "-layout", "-enc", "UTF-8", "-", "-"], input=data)
    header = checked(emit(text.decode("utf-8")), PIN["header_sha256"], HEADER)
    receipt = {key: PIN[key] for key in ("standard", "source_url", "pdf_sha256", "notice")}
    receipt.update(reference=REFERENCE, output_sha256={HEADER: PIN["header_sha256"]},
                   notes=["Table 10-5 log_band_size retains printed values for 44.1 kHz bands 6, 9 and 10 "
                          "(zero based), which differ from the logarithms of the printed widths."])
    output.mkdir(parents=True, exist_ok=True)
    (output / HEADER).write_bytes(header)
    (output / "ooa-dts-ace.json").write_bytes((json.dumps(receipt, indent=2) + "\n").encode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pdf", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        extract(args.pdf, args.output)
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")

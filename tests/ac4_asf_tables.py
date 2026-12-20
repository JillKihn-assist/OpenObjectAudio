#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Decode every ASF, DE and DRC codeword directly from the compiled ETSI C arrays."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
from zipfile import ZipFile

from isf_tables_tests import compile_program

ROOT = Path(__file__).resolve().parents[1]
PROBE = r"""
#include "ooa_ac4_asf.hpp"
#include <cstdio>
#include <cstdlib>
#include <iterator>
using int32 = std::int32_t;
using float32 = float;
using namespace ooa::ac4::asf;
static_assert(std::size(roots) == 18);

template<std::size_t N>
void verify(unsigned book, const int (&lengths)[N], const int32 (&codes)[N]) {
    for (std::size_t index = 0; index < N; ++index) {
        int node = roots[book];
        int bits = lengths[index];
        while (bits && node >= 0 && static_cast<std::size_t>(node) < std::size(tree)) {
            node = tree[node][(codes[index] >> --bits) & 1];
        }
        if (bits || node != -1 - static_cast<int>(index)) {
            std::fprintf(stderr, "AC-4 book %u, index %zu: node %d with %d bits left\n",
                         book, index, node, bits);
            std::exit(1);
        }
    }
}
"""


def verify(args, work):
    pin = json.loads((ROOT / "third_party/etsi/ac4-asf-pinned.json").read_text("utf-8"))
    archive = args.archive.read_bytes()
    if hashlib.sha256(archive).hexdigest() != pin["archive_sha256"]:
        raise ValueError("expected the pinned TS 103 190-1 ZIP")
    with ZipFile(io.BytesIO(archive)) as z:
        member = z.read(pin["member"])
    if hashlib.sha256(member).hexdigest() != pin["member_sha256"]:
        raise ValueError("expected the pinned TS 103 190-1 C attachment")
    # Compile the original declarations, independently of the generator's numeric parser.
    text = member.decode("ascii")
    asf = text[:text.index("/* Annex A.2")]
    metadata = text[text.index("/* Annex A.4"):text.index("/* Annex B")]
    start = text.index("const float32 RANDOM_NOISE_TABLE")
    noise = text[start:text.index("};", start) + 2]
    code = [PROBE, asf, metadata, noise, "int main() {",
            "    for (unsigned i = 0; i < 256; ++i) if (random_noise[i] != RANDOM_NOISE_TABLE[i]) return 1;"]
    names = ["ASF_HCB_SCALEFAC", *(f"ASF_HCB_{n}" for n in range(1, 12)),
             "DE_HCB_ABS_0", "DE_HCB_DIFF_0", "DE_HCB_ABS_1", "DE_HCB_DIFF_1", "DRC_HCB", "ASF_HCB_SNF"]
    for book, name in enumerate(names):
        code.append(f"    verify({book}, {name}_LEN, {name}_CW);")
    code.append("}")
    source = work / "verify.cpp"
    binary = work / ("verify.exe" if os.name == "nt" else "verify")
    source.write_bytes("\n".join(code).encode("ascii"))
    compile_program(args.cxx, source, binary, cpp=True, includes=[args.generated], sanitizers=args.sanitizers)
    subprocess.run([binary], check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("generated", type=Path)
    parser.add_argument("--cxx", default="c++")
    parser.add_argument("--sanitizers", action="store_true")
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

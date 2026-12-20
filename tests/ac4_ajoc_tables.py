#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check every A-JOC dry codeword and AC-4 QMF coefficient against the ETSI C arrays."""
import argparse
import json
from pathlib import Path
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


def verify(args, work):
    pin = json.loads((ROOT / "third_party/etsi/ac4-ajoc-pinned.json").read_text("utf-8"))
    part1 = checked_source(args.part1, pin["part1"])
    part2 = checked_source(args.part2, pin["part2"])
    window = part1[part1.index("/* Annex D.3 QWIN"):]
    dry = part2[:part2.index("const int AJOC_HCB_WET")]
    # Annex A.1.1 orders the six tables by parameter, then quantization step.
    names = [f"AJOC_HCB_DRY_{step}_{parameter}" for parameter in ("F0", "DF", "DT")
             for step in ("COARSE", "FINE")]
    check_tables(args, work, "ajoc", names, ["#include <bit>", window, dry], WINDOW_CHECK)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("part1", type=Path)
    parser.add_argument("part2", type=Path)
    parser.add_argument("generated", type=Path)
    parser.add_argument("--cxx", default="c++")
    parser.add_argument("--sanitizers", action="store_true")
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))

#!/usr/bin/env python3
"""Cross-check all generated ISF views against the original C arrays and decimal source."""
import argparse
import array
import hashlib
import json
import os
from pathlib import Path
import random
import re
import subprocess
import tempfile
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
# TS 103 190-2 Table 83 and A.27 speaker IDs in the C attachment's per-mode column order.
FORMATS = ["3100", "5300", "7300", "9500", "7530", "15951"]
MODES = {
    "2": [0, 1],
    "5": [0, 1, 2, 3, 4],
    "7": [0, 1, 2, 3, 4, 5, 6],
    "9": [0, 1, 2, 3, 4, 5, 6, 24, 25],
    "502": [0, 1, 2, 3, 4, 12, 13],
    "504": [0, 1, 2, 3, 4, 7, 8, 9, 10],
    "702": [0, 1, 2, 3, 4, 5, 6, 12, 13],
    "704": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10],
    "902": [0, 1, 2, 3, 4, 5, 6, 24, 25, 12, 13],
    "904": [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 24, 25],
}
LABELS = dict(zip([*range(11), 12, 13, 24, 25], """
    left right centre left_surround right_surround left_back right_back
    top_front_left top_front_right top_back_left top_back_right top_left top_right left_screen right_screen
""".split()))

# Compare the physical responses of the same encoded ring across output modes.
# This checks the labels consumed by clients independently of numeric speaker IDs.
PHYSICAL_RESPONSE = """
float response(const OamdIsfMatrixView& m, size_t row, IsfOutputSpeaker speaker) {
    auto col = std::find(m.outputs.begin(), m.outputs.end(), speaker);
    if (col == m.outputs.end()) std::exit(6);
    return m.coefficients[row * m.outputs.size() + (col - m.outputs.begin())];
}
bool nine_channel_ring_responses(const OamdIsfMatrixView& flat, const OamdIsfMatrixView& two,
                                 const OamdIsfMatrixView& four, const OamdIsfMatrixView& seven_two) {
    using S = IsfOutputSpeaker;
    for (size_t r = 0; r < flat.inputs.size(); ++r) {
        if (flat.inputs[r].ring == OamdRing::middle) {
            for (auto s : flat.outputs)
                if (response(two, r, s) != response(flat, r, s) ||
                    response(four, r, s) != response(flat, r, s)) return false;
            for (auto s : {S::top_left, S::top_right})
                if (response(two, r, s) != 0) return false;
        }
        if (flat.inputs[r].ring == OamdRing::upper) {
            for (auto s : flat.outputs)
                if (response(two, r, s) != 0 || response(four, r, s) != 0) return false;
            for (auto s : {S::top_left, S::top_right})
                if (response(two, r, s) != response(seven_two, r, s)) return false;
        }
    }
    return true;
}
"""

# The probe emits the matrix response to each input impulse followed by arbitrary signed PCM.
KERNEL = """
#include <ear/dsp/gain_interpolator.hpp>
void mix(const ooa::OamdIsfMatrixView& m) {
    size_t n = m.inputs.size() + 64;
    ear::dsp::LinearInterpMatrix::Point gains;
    std::vector<std::vector<float>> inputs(m.inputs.size(), std::vector<float>(n));
    std::vector<std::vector<float>> outputs(m.outputs.size(), std::vector<float>(n));
    std::vector<const float*> in;
    std::vector<float*> out;
    for (size_t r = 0; r < inputs.size(); ++r) {
        if (std::fread(inputs[r].data(), sizeof(float), n, stdin) != n) std::exit(2);
        auto row = m.coefficients.subspan(r * outputs.size(), outputs.size());
        gains.emplace_back(row.begin(), row.end());
        in.push_back(inputs[r].data());
    }
    for (auto& samples : outputs) out.push_back(samples.data());
    ear::dsp::LinearInterpMatrix::apply_constant(in.data(), out.data(), 0, n, gains);
    for (auto& samples : outputs) std::fwrite(samples.data(), sizeof(float), n, stdout);
}
"""


# The probes exchange raw float32 on stdin and stdout, which Windows opens in text mode.
BINARY_STDIO = """
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
static void binary_stdio(void) { _setmode(_fileno(stdin), _O_BINARY); _setmode(_fileno(stdout), _O_BINARY); }
#else
static void binary_stdio(void) {}
#endif
"""


def msvc(compiler):
    return Path(compiler).stem.lower() in ("cl", "clang-cl")


def compile_program(compiler, source, output, *, cpp, includes=(), libraries=(), sanitizers=False):
    """Builds one test program with a GCC/Clang-style or an MSVC-style driver."""
    if msvc(compiler):
        command = [compiler, "/nologo", "/std:c++20" if cpp else "/TC", "/EHsc",
                   *(f"/I{directory}" for directory in includes), *(["/fsanitize=address"] if sanitizers else []),
                   str(source), *map(str, libraries), f"/Fe{output}", f"/Fo{output.parent}\\"]
    else:
        command = [compiler, *(["-std=c++20"] if cpp else []), *(f"-I{directory}" for directory in includes),
                   str(source), *map(str, libraries),
                   *(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if sanitizers else []),
                   "-o", str(output)]
    subprocess.run(command, check=True)


def verify(args, work):
    pin = json.loads((ROOT / "third_party/etsi/isf-pinned.json").read_text())
    with ZipFile(args.archive) as z:
        data = z.read(pin["member"])
    if hashlib.sha256(data).hexdigest() != pin["member_sha256"]:
        raise ValueError("expected pinned ETSI C attachment")
    source = data.decode("ascii")
    c_code = ['#include <stdio.h>', BINARY_STDIO, source, 'int main(void) {', 'binary_stdio();']
    cpp_code = ['#include "ooa_etsi_isf_tables.hpp"', '#include <cstdio>', '#include <cstdlib>',
                '#include <iterator>', BINARY_STDIO, 'using namespace ooa;', 'using namespace ooa::etsi_ts103190;']
    cpp_code += ['#include <algorithm>', PHYSICAL_RESPONSE]
    if args.libear_prefix:
        cpp_code.append(KERNEL)
    cpp_code += ['int main() {', 'binary_stdio();', 'size_t index = 0;', 'static_assert(std::size(isf_matrices) == 60);']
    for fmt, code in enumerate(FORMATS):
        views = [fmt * len(MODES) + list(MODES).index(m) for m in ("9", "902", "904", "702")]
        arguments = ", ".join(f"isf_matrices[{i}]" for i in views)
        cpp_code += [f'if (!nine_channel_ring_responses({arguments})) {{',
                     f'    std::fprintf(stderr, "SR{code}: screen or height response mismatch\\n"); return 6; }}']
    rng = random.Random(1902)
    parsed = array.array("f")
    stimuli = array.array("f")
    expected = []
    for fmt, code in enumerate(FORMATS):
        counts = [15, 9, 5, 1] if fmt == 5 else list(map(int, code))
        for mode, outputs in MODES.items():
            name = f"SR{code}_to_{mode}"
            rows, cols = sum(counts), len(outputs)
            body = source.split(f"float {name}[")[1].split("};")[0].split("=", 1)[1]
            values = array.array("f", (float(token[:-1]) for token in re.findall(r"[^\s{},]+f", body)))
            if len(values) != rows * cols:
                raise ValueError(f"bad shape for {name}")
            parsed.extend(values)
            c_code += [f'fwrite({name}, sizeof {name}, 1, stdout);']
            cpp_code += ['{ const auto& m = isf_matrices[index++];',
                         f'if (m.inputs.size() != {rows} || m.outputs.size() != {cols}) return 3;']
            pos = 0
            for ring, count in zip(("middle", "upper", "lower", "zenith"), counts):
                for number in range(1, count + 1):
                    cpp_code += [f'if (m.inputs[{pos}] != OamdIsfSlot{{{fmt}, OamdRing::{ring}, {number}}}) return 4;']
                    pos += 1
            for col, label in enumerate(outputs):
                cpp_code += [f'if (m.outputs[{col}] != IsfOutputSpeaker::{LABELS[label]}) return 5;']
            cpp_code += ['std::fwrite(m.coefficients.data(), sizeof(float), m.coefficients.size(), stdout);']
            if args.libear_prefix:
                cpp_code.append('mix(m);')
                inputs = [array.array("f", [float(i == j) for j in range(rows)] +
                                      [rng.uniform(-0.05, 0.05) for _ in range(64)]) for i in range(rows)]
                for samples in inputs:
                    stimuli.extend(samples)
                reference = [sum(values[i * cols + j] * inputs[i][t] for i in range(rows))
                             for j in range(cols) for t in range(rows + 64)]
                expected.append((name, values, reference, rows))
            cpp_code.append('}')
    c_code += ['return 0;', '}']
    cpp_code.append('}')
    c_file, cpp_file = work / "original.c", work / "generated.cpp"
    c_file.write_text("\n".join(c_code))
    cpp_file.write_text("\n".join(cpp_code))
    suffix = ".exe" if os.name == "nt" else ""
    original, generated = work / f"original{suffix}", work / f"generated{suffix}"
    # MSVC's driver compiles C as well, so it serves when no C compiler is given.
    cc = args.cc or (args.cxx if msvc(args.cxx) else "cc")
    compile_program(cc, c_file, original, cpp=False)
    includes, libraries = [ROOT / "include", args.generated], []
    if args.libear_prefix:
        includes.append(args.libear_prefix / "include")
        libraries.append(next(path for path in (args.libear_prefix / "lib/libear.a", args.libear_prefix / "lib/ear.lib")
                              if path.is_file()))
    compile_program(args.cxx, cpp_file, generated, cpp=True, includes=includes, libraries=libraries,
                    sanitizers=args.sanitizers)
    if subprocess.check_output([original]) != parsed.tobytes():
        raise ValueError("C arrays and Python binary32 conversion differ")
    actual = array.array("f")
    actual.frombytes(subprocess.check_output([generated], input=stimuli.tobytes()))
    if not args.libear_prefix:
        if actual != parsed:
            raise ValueError("generated views differ from C arrays")
        return
    offset = 0
    worst = 0.
    for name, values, reference, rows in expected:
        if actual[offset:offset + len(values)] != values:
            raise ValueError(f"generated coefficients differ for {name}")
        offset += len(values)
        for t, ref in enumerate(reference):
            error = abs(actual[offset + t] - ref)
            limit = 0 if t % (rows + 64) < rows else 2e-7
            if not error <= limit:
                raise ValueError(f"{name}, sample {t}: error {error} exceeds {limit}")
            worst = max(worst, error)
        offset += len(reference)
    if offset != len(actual):
        raise ValueError("unexpected output size")
    print(f"libear impulse and random PCM on all 60 matrices; maximum absolute error {worst:.3g}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("generated", type=Path)
    parser.add_argument("--cc", help="C compiler (default: cc, or the --cxx driver when it is MSVC's)")
    parser.add_argument("--cxx", default="c++")
    parser.add_argument("--libear-prefix", type=Path)
    parser.add_argument("--sanitizers", action="store_true")
    with tempfile.TemporaryDirectory() as directory:
        verify(parser.parse_args(), Path(directory))
    print("60 matrix views match the compiled C arrays, Python binary32 values, ring labels and speaker indices")

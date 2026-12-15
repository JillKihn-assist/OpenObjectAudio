# SPDX-License-Identifier: Apache-2.0
"""Generate DTS LBR decoder tables from ETSI TS 102 114 V1.6.1 clause 9.9."""
import re


# Table 9-17, group 4, frequency 320, main FL phase 0 and secondary FR
# with amplitude difference 1. Codewords are in bitstream reading order.
_PHASE = ("01", "00", "1000", "1011", "101010", "10100", "1001", "11")
_ESCAPE = "101011"
NOTES = (
    "9-41 repeats index 33 with the same value. Indices 47-55 extend the printed "
    "amplitudes by doubling the value two indices earlier. Synthetic 5.1 tones "
    "in FFmpeg 9.1 confirm the two-step ratios through 55.",
    "9-59 labels two columns rsdAmp. The final column is used for rsdAppx in 9-29.",
    "9-59 dPH rows 0-13 duplicate dAmp, leaving 14-17 unreachable. Synthetic 5.1 "
    "phase probes with FFmpeg 9.1 give codes 0-7 " + ", ".join(_PHASE) +
    " in reading order. The rebuilt tree matches all four printed tail rows. "
    f"Prefix {_ESCAPE} reaches the escape leaf at row 15. Direct and escaped "
    "tone and residual probes use a three-bit width plus one, in contrast "
    "to the printed offset of four in Table 9-18.",
)


def _rows(body):
    for line in body.splitlines():
        fields = line.split()
        if fields and fields[0].isdigit() and fields[1:2] != ["ETSI"]:
            yield fields


def _values(name, fields):
    if any(not re.fullmatch(r"-?\d+(?:,\d+)?(?:e[+-]\d+)?", v) for v in fields):
        raise ValueError(f"LBR {name}: invalid number in {fields}")
    return [v.replace(",", ".") for v in fields]


def _indexed(body, name, count, first=0):
    """Reassemble parallel columns by printed index. Table 9-41 repeats 33."""
    values = {}
    for fields in _rows(body):
        if len(fields) % 2:
            raise ValueError(f"LBR {name}: incomplete index/value pair")
        for i, v in zip(fields[::2], fields[1::2]):
            if values.setdefault(int(i), v) != v:
                raise ValueError(f"LBR {name}: conflicting values at {i}")
    indices = range(first, first + count)
    if sorted(values) != list(indices):
        raise ValueError(f"LBR {name}: expected indices {first} through {indices[-1]}")
    return [values[i] for i in indices]


def _array(name, fields, kind="double"):
    values = _values(name, fields)
    yield f"inline constexpr std::array<{kind}, {len(values)}> {name}{{"
    for i in range(0, len(values), 4):
        yield "    " + ", ".join(values[i:i + 4]) + ","
    yield "};"


def _matrix(body, name, height, width):
    rows = list(_rows(body))
    if len(rows) != height:
        raise ValueError(f"LBR {name}: expected {height} rows")
    yield f"inline constexpr double {name}[{height}][{width}]{{"
    for i, (index, *fields) in enumerate(rows):
        if int(index) != i or len(fields) != width:
            raise ValueError(f"LBR {name}: invalid row {i}")
        yield "    {" + ", ".join(_values(name, fields)) + "},"
    yield "};"


def _parallel(body, columns, kind="double"):
    """Tables 9-45 to 9-50 and 9-52 to 9-53 share rows with staggered starts."""
    rows = list(_rows(body))
    if len(rows) != max(start + size for _, start, size in columns):
        raise ValueError("LBR: unexpected parallel table height")
    for name, start, size in columns:
        values = []
        for i, row in enumerate(rows[start:start + size]):
            if len(row) < 2 or row[0] != str(i):
                raise ValueError(f"LBR {name}: missing index {i}")
            values.append(row[1])
            del row[:2]
        yield from _array(name, values, kind)


def _phase_book(books):
    # A preorder traversal assigns the 0-child the next row, as in 9-59.
    symbols = {word: i for i, word in enumerate(_PHASE, 1)}
    symbols[_ESCAPE] = 0
    nodes = sorted({word[:i] for word in symbols for i in range(len(word) + 1)})
    rows = [books["dPh"][0]]
    for i, word in enumerate(nodes):
        if word in symbols:
            rows.append((0xff, symbols[word]))
        else:
            rows.append((1, nodes.index(word + "1") - i))
    first = len(books["dAmp"])
    if books["dPh"] != books["dAmp"] + rows[first:]:
        raise ValueError("LBR: unexpected 9-59 phase table")
    return rows


def _book(name, rows):
    # 9-18 starts at row 1. Every non-terminal entry has two forward offsets.
    # Validate the whole tree here so bit-driven walks stay in the generated array.
    pending = [1]
    visited = set()
    leaves = set()
    while pending:
        i = pending.pop()
        if i in visited or i >= len(rows):
            raise ValueError(f"LBR {name}: invalid branch to row {i}")
        visited.add(i)
        a, b = rows[i]
        if a == 0xff:
            if b in leaves:
                raise ValueError(f"LBR {name}: duplicate symbol {b}")
            leaves.add(b)
        else:
            pending.extend((i + a, i + b))
    if visited != set(range(1, len(rows))) or 0 not in leaves:
        raise ValueError(f"LBR {name}: incomplete Huffman tree")
    yield f"inline constexpr Hop {name}Rows[]{{"
    for i in range(0, len(rows), 6):
        yield "    " + " ".join(f"{{{a}, {b}}}," for a, b in rows[i:i + 6])
    yield "};"


def _codebooks(body):
    yield "struct Hop { std::uint8_t a, b; };"
    yield "using Codebook = std::span<const Hop>;"
    groups = (
        ("prsDist0", "prsDist1", "prsDist2", "prsDist3", "prsDist4", "tnlScf"),
        ("rsdAmp", "fstRsdAmp", "dPh", "dAmp", "rsdAppx"),
        ("stGrid", "avgG3"),
    )
    tables = re.split(r"Table 9-(?:58|59|60):", body)[1:]
    if len(tables) != len(groups):
        raise ValueError("LBR: missing index hopping tables")
    for names, table in zip(groups, tables):
        books = {name: [] for name in names}
        for index, *fields in _rows(table):
            if not fields or len(fields) % 2 or len(fields) > 2 * len(names):
                raise ValueError(f"LBR: invalid Huffman columns at row {index}")
            for name, a, b in zip(names, fields[::2], fields[1::2]):
                if len(books[name]) != int(index):
                    raise ValueError(f"LBR {name}: unexpected row {index}")
                books[name].append((int(a, 16), int(b, 16)))
        if "dPh" in books:
            books["dPh"] = _phase_book(books)
        for name, rows in books.items():
            yield from _book(name, rows)
            if not name.startswith("prsDist"):
                yield f"inline constexpr Codebook {name}{{{name}Rows}};"
    yield "inline constexpr Codebook prsDist[]{prsDist0Rows, prsDist1Rows, prsDist2Rows, prsDist3Rows, prsDist4Rows};"


def emit(text: str) -> str:
    body = re.search(r"^9\.9 +Tables *$(.*?)^Annex A \(informative\):", text, re.M | re.S)
    sections = re.split(r"^9\.9\.\d+ +", body[1], flags=re.M)[1:] if body else []
    if len(sections) != 10:
        raise ValueError("missing ETSI clause 9.9")
    amplitude, envelope, correction, _, residuals, window, deltas, steps, _, codes = sections
    levels = _indexed(amplitude, "9-41", 47)
    while len(levels) < 56:
        levels.append(str(2 * int(levels[-2])))
    step16, _, step24 = steps.partition("Table 9-55:")
    lines = [
        "// ETSI TS 102 114 V1.6.1 (2019-08), clause 9.9. See provenance.json.",
        "// Copyright (c) ETSI 2019 and European Broadcasting Union 2019. All rights reserved.",
        "#pragma once", "#include <array>", "#include <cstdint>", "#include <span>", "",
        "namespace ooa::dts::lbr::tables {",
        *_array("linearAmplitude", levels),
        *_array("wavSynEnvelope", _indexed(envelope, "9-42", 64)),
        *_matrix(correction, "correction", 32, 11),
        *_parallel(residuals, (("residualLevels16", 0, 16), ("residualLevels8", 0, 8),
                               ("residualLevels3", 0, 3), ("residualQuant10", 7, 2),
                               ("residualLevels5", 11, 5), ("residualQuant16", 13, 2))),
        *_array("longWindow", _indexed(window, "9-51", 128, first=1)),
        *_parallel(deltas, (("lfeDelta16", 0, 8), ("lfeDelta24", 0, 32)), "int"),
        *_array("lfeStep16", _indexed(step16, "9-54", 101)),
        *_array("lfeStep24", _indexed(step24, "9-55", 144)),
        *_codebooks(codes),
        "} // namespace ooa::dts::lbr::tables", "",
    ]
    return "\n".join(lines)

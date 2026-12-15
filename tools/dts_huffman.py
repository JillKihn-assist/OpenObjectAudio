# SPDX-License-Identifier: Apache-2.0
"""Build Core Huffman trees from ETSI TS 102 114 V1.6.1 Annex D.5."""
import re


CORRECTIONS = {
    "standard": "ETSI TS 102 114 V1.2.1",
    "source_url": "https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.02.01_60/ts_102114v010201p.pdf",
    "reference": "Table D.65 p. 76, final four levels omitted on V1.6.1 p. 237. "
                 "Table D.129 p. 97, missing minus sign on the second level 37 on V1.6.1 p. 249.",
}

# Tables 5-23 to 5-26. Scale factors have their own 129-level family.
_FAMILIES = {
    3: "A", 4: "ABCD", 5: "ABC", 7: "ABC", 9: "ABC", 12: "ABCDE", 13: "ABC",
    17: "ABCDEFG", 25: "ABCDEFG", 33: "ABCDEFG", 65: "ABCDEFG", 129: "ABCDEFG",
    "scale": "ABCDE",
}


def _read_books(text):
    section = re.search(r"^D\.5 +Huffman Code Books *$(.*?)^D\.6 +Block Code Books *$", text, re.M | re.S)
    if not section:
        raise ValueError("missing ETSI Annex D.5")
    books = {}
    # Adjacent headings can be staggered. Multiple columns under a single
    # heading are continuations of one book (D.5.12).
    groups = re.split(r"((?:\s*Table S?[A-G]\d+)+)", section[1])
    for headings, body in zip(groups[1::2], groups[2::2]):
        names = re.findall(r"Table (S?[A-G]\d+)", headings)
        for name in names:
            if name in books:
                raise ValueError(f"duplicate Huffman table {name}")
            books[name] = []
        levels = int(re.search(r"\d+", names[0])[0])
        for line in body.splitlines():
            if not re.fullmatch(r"[\d -]+", line.strip()):
                continue
            # Only the code column uses spaces as thousands separators.
            entries = re.findall(r"(-?\d+) +(\d+) +(\d+(?: \d{3})?)", line)
            if len(names) == 1:
                columns = names * len(entries)
            else:
                columns = [name for name in names if len(books[name]) < levels]
            if not entries or len(entries) > len(columns):
                raise ValueError(f"invalid Huffman columns in {names}")
            for name, (value, width, code) in zip(columns, entries):
                books[name].append((int(value), int(width), int(code.replace(" ", ""))))
    return books


def _correct(books):
    # V1.2.1 Table D.65 ends in six consecutive descending 15-bit codes.
    rows = books.get("D65", [])
    if len(rows) != 61 or rows[-1][:2] != (-30, 15):
        raise ValueError("unexpected V1.6.1 Table D65 ending")
    code = rows[-1][2]
    rows.extend((level, 15, code - i) for i, level in enumerate((31, -31, 32, -32), 1))

    # V1.2.1 Table D.129 orders each pair by positive then negative level.
    rows = books.get("D129", [])
    pair = [i for i, row in enumerate(rows) if row[0] == 37]
    if len(pair) != 2:
        raise ValueError("unexpected V1.6.1 Table D129 pair")
    rows[pair[1]] = (-37, *rows[pair[1]][1:])


def _tree(name, levels, rows):
    low = {4: 0, 12: 1}.get(levels, -(levels // 2))
    if sorted(value for value, _, _ in rows) != list(range(low, low + levels)):
        raise ValueError(f"invalid level set in {name}")
    leaves = {}
    for value, width, code in rows:
        if not 1 <= width <= 16 or not 0 <= code < 1 << width:
            raise ValueError(f"invalid code for {name} level {value}")
        leaves[f"{code:0{width}b}"] = value - 64
    prefixes = {word[:i] for word in leaves for i in range(len(word))}
    if len(leaves) != levels or prefixes.intersection(leaves) or len(prefixes) != levels - 1:
        raise ValueError(f"{name} is not a complete prefix code")
    nodes = sorted(prefixes)
    links = {prefix: i for i, prefix in enumerate(nodes)}
    links.update(leaves)
    return [(links[p + "0"], links[p + "1"]) for p in nodes]


def emit(text: str) -> str:
    books = _read_books(text)
    _correct(books)
    output = []
    for suffix, letters in _FAMILIES.items():
        levels = 129 if suffix == "scale" else suffix
        prefix = "S" if suffix == "scale" else ""
        output.append(f"inline constexpr std::int16_t huffman_{suffix}[][{levels - 1}][2] = {{")
        for letter in letters:
            name = f"{prefix}{letter}{levels}"
            if name not in books:
                raise ValueError(f"missing Huffman table {name}")
            nodes = _tree(name, levels, books[name])
            output.append(f"    {{ // {name}")
            for i in range(0, len(nodes), 8):
                output.append("        " + " ".join(f"{{{a}, {b}}}," for a, b in nodes[i:i + 8]))
            output.append("    },")
        output.append("};")
    return "\n".join(output) + "\n"

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa_dts_tables.hpp>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ooa::dts::core {

// TS 102 114 §D.5. Each generated tree has root 0, positive child indices
// and leaves encoded as level - 64. All codewords terminate within 16 bits.
template<class Bits, std::size_t Books, std::size_t Nodes>
int read_huffman(Bits& bits, unsigned selector, const std::int16_t (&trees)[Books][Nodes][2]) {
    if (selector >= Books) throw std::string_view("invalid_dts_core_huffman_selector");
    const auto& tree = trees[selector];
    int node = 0;
    do {
        node = tree[node][bits.read(1)];
    } while (node > 0);
    return node + 64;
}

template<class Bits>
int huffman(Bits& bits, unsigned levels, unsigned selector) {
    switch (levels) {
        case 3: return read_huffman(bits, selector, tables::huffman_3);
        case 4: return read_huffman(bits, selector, tables::huffman_4);
        case 5: return read_huffman(bits, selector, tables::huffman_5);
        case 7: return read_huffman(bits, selector, tables::huffman_7);
        case 9: return read_huffman(bits, selector, tables::huffman_9);
        case 12: return read_huffman(bits, selector, tables::huffman_12);
        case 13: return read_huffman(bits, selector, tables::huffman_13);
        case 17: return read_huffman(bits, selector, tables::huffman_17);
        case 25: return read_huffman(bits, selector, tables::huffman_25);
        case 33: return read_huffman(bits, selector, tables::huffman_33);
        case 65: return read_huffman(bits, selector, tables::huffman_65);
        case 129: return read_huffman(bits, selector, tables::huffman_129);
        default: throw std::string_view("invalid_dts_core_huffman_levels");
    }
}

// Table 5-24 assigns SHUFF a separate set of 129-level books.
template<class Bits>
int scale_huffman(Bits& bits, unsigned selector) {
    return read_huffman(bits, selector, tables::huffman_scale);
}

} // namespace ooa::dts::core

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../../third_party/mpegh-aac/spectral.hpp"

#include <ooa/bit_reader.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <utility>

namespace ooa::aac {

using Branch = std::array<std::uint16_t, 2>;

// A complete prefix code has one fewer branch than symbols. Number
// the branches first, followed by the leaves in codebook order.
template<std::size_t Symbols, class Entry>
consteval auto prefix_tree(Entry entry) {
    std::array<Branch, Symbols - 1> nodes{};
    std::uint16_t branches = 1;
    for (unsigned i = 0; i < Symbols; ++i) {
        const auto [code, width] = entry(i);
        unsigned node = 0;
        for (unsigned k = width; k > 0; --k) {
            auto& link = nodes[node][(code >> (k - 1)) & 1];
            if (k == 1) link = static_cast<std::uint16_t>(nodes.size() + i);
            else if (!link) link = branches++;
            node = link;
        }
    }
    return nodes;
}

template<class Read>
unsigned symbol(BitReader& bits, Read read, std::span<const Branch> nodes) {
    unsigned node = 0;
    while (node < nodes.size()) node = nodes[node][read(bits, 1)];
    return node - static_cast<unsigned>(nodes.size());
}

template<class Read>
static int scale_delta(BitReader& bits, Read read) {
    using namespace ooa::mpegh::aac;
    static constexpr auto tree = prefix_tree<std::size(scalefactor_code)>([](unsigned i) {
        return std::pair{scalefactor_code[i], scalefactor_bits[i]};
    });
    return static_cast<int>(symbol(bits, read, tree)) - 60;
}

} // namespace ooa::aac

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa_ac4_asf.hpp>
#include <string_view>

namespace ooa::ac4 {

// Both spectral and metadata words use the same local prefix tree.
struct AsfBits {
    BitReader bits;

    unsigned read(unsigned width = 1) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw std::string_view{"truncated AC-4 ASF field"};
        return static_cast<unsigned>(value);
    }

    int symbol(unsigned book) {
        int node = static_cast<int>(asf::roots[book]);
        do {
            node = asf::tree[node][read()];
        } while (node >= 0);
        return -1 - node;
    }
};

} // namespace ooa::ac4

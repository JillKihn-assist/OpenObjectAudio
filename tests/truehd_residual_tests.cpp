// SPDX-License-Identifier: Apache-2.0
#include "../src/truehd_residual.hpp"

#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using ooa::BitReader;
using ooa::detail::read_truehd_residual;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

void sequence(unsigned book, unsigned lsbs, unsigned quant, int offset, std::size_t length,
              std::initializer_list<std::uint8_t> bytes, std::initializer_list<int> expected) {
    BitReader bits(bytes);
    CHECK(bits.limit(length));
    for (const auto sample : expected) {
        std::int32_t residual{};
        CHECK(read_truehd_residual(bits, book, lsbs, quant, offset, residual));
        CHECK(residual == sample);
    }
    CHECK(bits.remaining_bits() == 0);
}

void reject(unsigned book, unsigned lsbs, unsigned quant, int offset,
            std::uint8_t first = 0xff, unsigned length = 32) {
    const std::uint8_t data[]{first, 0, 0, 0};
    BitReader bits(data);
    CHECK(bits.limit(length));
    std::int32_t residual = 42;
    CHECK(!read_truehd_residual(bits, book, lsbs, quant, offset, residual));
    CHECK(bits.position() == 0 && residual == 42);
}
} // namespace

int main() try {
    // Every Huffman symbol in increasing order with suffixes 00, 01, 10, 11
    // cycling. PCM checked with FFmpeg 9.1 on self-authored mono FBA blocks
    // with no prediction, matrix or output shift.
    sequence(0, 5, 2, -3, 24, {0x05, 0x39, 0x77}, {-28, -24, -20, -16, -12, -8, -4, 0});
    sequence(1, 6, 4, 1, 132,
             {0x00, 0x80, 0x28, 0x18, 0x1c, 0x20, 0xa6, 0x9d, 0x33, 0xe7, 0xa8, 0x95, 0x19,
              0x0e, 0x82, 0x20, 0x50},
             {-560, -480, -400, -320, -304, -224, -144, -64, -48, 32, 112, 192, 208, 288,
              368, 448, 464, 544});
    sequence(2, 6, 4, -2, 120,
             {0x00, 0x80, 0x28, 0x18, 0x1c, 0x20, 0xa6, 0xbc, 0x6a, 0xc9, 0xd1, 0x10, 0xa8,
              0x32, 0x07},
             {-544, -464, -384, -304, -288, -208, -128, -48, -32, 48, 128, 208, 224, 304, 384, 464});
    sequence(3, 6, 4, 5, 115,
             {0x00, 0x80, 0x28, 0x18, 0x1c, 0x20, 0xa6, 0xec, 0x55, 0x32, 0x3a, 0x11, 0x05,
              0x40, 0xc0},
             {-400, -320, -240, -160, -144, -64, 16, 96, 112, 192, 272, 352, 368, 448, 528});
    sequence(3, 8, 8, -1, 7, {0x36}, {-512, -256, 0}); // 001 1 011
    sequence(0, 0, 8, -23, 0, {}, {-5888});
    sequence(1, 24, 0, 0, 54, {0xb0, 0, 0, 0x19, 0xff, 0xff, 0xfc}, {-8388608, 8388607});

    // The residual before prediction can be wider than the final 24-bit PCM.
    sequence(0, 31, 15, -16384, 16, {0x00, 0x00}, {-1610612736});
    sequence(0, 31, 0, 16383, 31, {0xff, 0xff, 0xff, 0xfe}, {1073758206});

    for (unsigned book = 1; book <= 3; ++book) {
        reject(book, 0, 0, 0, 0x00); // 00, no unary terminator
        reject(book, 0, 0, 0, 0x40); // 01, no unary terminator
        reject(book, 0, 0, 0, 0x01, 7); // truncated unary tail
        reject(book, 6, 4, 0, 0xff, 5 - book); // short low bits
        reject(book, 7, 8, 0);
        reject(book, 25, 4, 0);
    }
    reject(1, 0, 0, 0, 0xff, 2);
    reject(0, 32, 0, 0);
    reject(0, 16, 16, 0);
    reject(0, 0, 0, -16385);
    reject(0, 0, 0, 16384);
    reject(4, 0, 0, 0);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

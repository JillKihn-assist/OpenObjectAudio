// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/ace_bits.hpp"

#include <array>
#include <stdexcept>
#include <vector>

namespace {
using namespace ooa::dts::ace;
using namespace std::literals;

#define CHECK(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

void uniform_codes(unsigned n) {
    // Truncated binary: count short words by Kraft's equality, then enumerate
    // the code tree in increasing order. Include both ends of a 32-bit tree.
    unsigned width = 0;
    while ((std::uint64_t{1} << width) < n) ++width;
    const auto shorter = (std::uint64_t{1} << width) - n;
    for (unsigned i = 0; i < n; ++i) {
        const auto size = width - (i < shorter);
        const auto code = i < shorter ? i : i + shorter;
        const auto word = code << (32 - size);
        const std::uint8_t bytes[]{std::uint8_t(word >> 24), std::uint8_t(word >> 16),
                                   std::uint8_t(word >> 8), std::uint8_t(word)};
        Bits bits(bytes);
        CHECK(bits.uniform(n) == i && bits.used() == size);
        if (n > 1024 && i == 10) i = n - 12;
    }
}

void alphabets() {
    for (unsigned n = 1; n < 256; ++n) {
        uniform_codes(n);
        for (unsigned centre = 0; centre < n; ++centre) {
            std::vector<bool> seen(n);
            for (unsigned i = 0; i < n; ++i) {
                const unsigned index = center_map(n, centre, i);
                CHECK(index < n && !seen[index] && ((i == 0) == (index == centre)));
                seen[index] = true;
            }
        }
    }
    uniform_codes(4280561376u);
    uniform_codes(0xffffffffu);
}

void bounds() {
    // Full unary suffix without a terminator. A failed subsequent read
    // must not consume the missing byte.
    const std::uint8_t zeros[]{0};
    Bits last(zeros);
    CHECK(last.unary(9) == 8 && last.left() == 0);
    try { (void)last.read(1); CHECK(false); }
    catch (std::string_view e) { CHECK(e == "short_ace_payload"sv && last.used() == 8); }
    const std::uint8_t rice[]{0b11000000};
    Bits invalid(rice);
    try { (void)invalid.golomb(18, 2); CHECK(false); }
    catch (std::string_view e) { CHECK(e == "invalid_ace_golomb_code"sv); }
    const std::uint8_t escape[]{0x1f,0xff,0xff,0xff,0xff,0xff};
    Bits limit(escape);
    try { (void)limit.vlc({2,7,9,13}, {24,32}); CHECK(false); }
    catch (std::string_view e) { CHECK(e == "invalid_ace_size"sv); }
    // Table 8-13 escape after the 15th unary zero.
    const std::uint8_t extended[]{0,1,0xe0};
    Bits limited(extended);
    CHECK(limited.limited(64, 0, 15) == 60 && limited.used() == 21);
}
} // namespace

int main() {
    alphabets();
    bounds();
}

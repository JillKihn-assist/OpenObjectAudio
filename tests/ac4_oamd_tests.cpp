// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/oamd.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
using ooa::ac4::OamdState;
using Data = std::vector<std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

Data pack(std::string_view fields) {
    Data bytes;
    unsigned bit = 0;
    for (char c : fields) {
        if (c == ' ') continue;
        CHECK(c == '1' || c == '0');
        if (!(bit % 8)) bytes.push_back(0);
        if (c == '1') bytes.back() |= static_cast<std::uint8_t>(0x80U >> (bit % 8));
        ++bit;
    }
    return bytes;
}

void reject(OamdState& state, std::span<const std::uint8_t> data, unsigned objects, bool independent,
            unsigned samples = 2048, bool unsupported = false) {
    try {
        (void)state.decode(data, objects, independent, samples, independent);
    } catch (std::string_view error) {
        CHECK(error.starts_with("unsupported ") == unsupported);
        return;
    }
    CHECK(false);
}

void motion() {
    // Self-authored separate OAMD. One timeline followed by all three
    // updates of signal 0, then all three updates of signal 1.
    const auto packet = pack(
        "1 1 0 0 1 10 11 011 000000 01 000011 11 1 0111 001011 11 0 00101010101 "
        "0 0 10 0 001110 00101 000000 111111 0 1111 1 1 0 "
        "0 0 0 0 0 001111 0 1 001 1 011 100 011 0 "
        "0 1 1 0 "
        "0 0 0 11 011111 000000 1 1111 1 1 0 "
        "0 0 0 0 11 0 0 0 111110 011111 0 0111 1 1 0 "
        "1 0");
    OamdState state;
    for (std::size_t end = 0; end < packet.size(); ++end)
        reject(state, std::span(packet).first(end), 2, true);
    const auto updates = state.decode(packet, 2, true, 2048, true);
    constexpr unsigned samples[]{24, 120, 376}, ramps[]{512, 1001, 341};
    CHECK(updates.size() == 6);
    for (unsigned i = 0; i < 6; ++i) {
        const auto& u = updates[i];
        CHECK(u.signal_index == i % 2 && u.sample_offset == samples[i / 2]);
        CHECK(u.ramp_samples == ramps[i / 2] && u.active == (i != 5));
    }
    // Same-time gain inheritance crosses signals, even when signal 0
    // changes its gain between updates and the bitstream is object-major.
    CHECK(std::abs(updates[0].gain - 1.1220184543019633) < 1e-14);
    CHECK(std::abs(updates[2].gain - 0.8912509381337456) < 1e-14);
    CHECK(updates[1].gain == updates[0].gain && updates[3].gain == updates[2].gain);
    CHECK(updates[0].priority == 5.0 / 31 && updates[1].priority == 1);
    CHECK(updates[0].x == 0 && updates[0].y == 1 && updates[0].z == -1);
    CHECK(updates[1].x == 0.5 && updates[1].y == 0 && updates[1].z == 1);
    CHECK(updates[2].x == 3.0 / 62 && updates[2].y == 58.0 / 62 && updates[2].z == -12.0 / 15);
    CHECK(updates[3].x == 1 && updates[3].y == 0.5 && updates[3].z == -7.0 / 15);
    CHECK(updates[4].gain == updates[2].gain && updates[4].x == updates[2].x);
    CHECK(updates[5].gain == 0 && updates[5].priority == 0);
    CHECK(updates[5].x == 0.5 && updates[5].y == 0.5 && updates[5].z == 0);

    // An AU with no updates preserves the predictor. A failed AU also
    // leaves both objects intact, even after reading the first object.
    CHECK(state.decode(pack("0 1 0 000"), 2, false, 2048, false).empty());
    CHECK(state.decode(pack("0 1 0 000"), 2, true, 2048, false).empty());
    reject(state, pack("0 1 0 000"), 2, true); // I-frame even after earlier updates.
    reject(state, pack("0 1 0 001 000000 00 1 0 0 1 1 0"), 2, false, 2048, true);
    const auto next = state.decode(pack(
        "0 1 10 10 001 000001 10 "
        "0 1 0 1 001 1 100 011 100 0 "
        "0 0 1 0 0 0 011111 011111 1 0000 0 001 000 0 0000 0"), 2, false, 2048, false);
    CHECK(next.size() == 2 && next[0].sample_offset == 40 && next[0].ramp_samples == 1536);
    CHECK(next[0].x == 0 && next[0].y == 61.0 / 62 && next[0].z == -1);
    CHECK(next[0].gain == updates[4].gain && next[0].priority == 1);
    CHECK(next[1].active && next[1].gain == 1 && next[1].priority == 1);
}

void levels_and_clock() {
    OamdState state;
    const auto updates = state.decode(pack(
        "0 1 10 0 001 000000 00 "
        "0 0 0 0 000000 000000 000000 0 0000 1 1 0 "
        "0 0 0 0 111111 000000 000000 0 0000 1 1 0 "
        "0 0 0 10 000000 000000 0 0000 1 1 0 "
        "0 0 11 10000 000000 000000 0 0000 1 1 0 "
        "0 1 000000 000000 0 0000 1 1 0"), 5, true, 2048, true);
    CHECK(updates.size() == 5 && updates[0].sample_offset == 16 && !updates[0].ramp_samples);
    CHECK(std::abs(updates[0].gain - 5.623413251903491) < 1e-14);
    CHECK(std::abs(updates[1].gain - 0.0035481338923357532) < 1e-15);
    CHECK(updates[2].active && updates[2].gain == 0 && updates[2].priority == 1);
    CHECK(updates[3].gain == 1 && updates[3].priority == 16.0 / 31);
    CHECK(updates[4].gain == 1 && updates[4].priority == 1);

    // 29.97 fps. The last PCM sample of a 1602-sample output AU is
    // outside a 1601-sample AU. The coded ramp can extend into the next AU.
    const auto edge = pack("0 1 11 00001 001 110010 11 1 1111 1 0");
    reject(state, edge, 1, true, 1601);
    const auto valid = state.decode(edge, 1, true, 1602, true);
    CHECK(valid.size() == 1 && valid[0].sample_offset == 1601 && valid[0].ramp_samples == 2048);
}

void boundaries() {
    OamdState state;
    reject(state, pack("0 1 0 001 000000 00 0 1 1 0"), 1, false); // No previous AU.
    reject(state, pack("0 1 0 000"), 1, true);
    reject(state, pack("0 1 0 010 000001 00 000001 00 1 0 1 0"), 1, true);
    reject(state, pack("0 1 0 010 000010 00 000001 00 1 0 1 0"), 1, true);
    reject(state, pack("0 1 0 001 000000 00 0 0 0 11 000000 000000 0 0000 1 1 0"), 1, true);
    reject(state, pack("0 1 0 001 000000 00 1 0 00000000"), 1, true);
    reject(state, pack("1 1 0 1 1 000 00000000"), 1, true); // Two common bytes declared.
    reject(state, pack("0 1 0 001 000000 00 1 1 0001 00000000"), 1, true);

    for (const auto fields : {"0 0", "1 1 0 1 0 00000000",
                              "0 1 0 001 000000 00 1 1 0000 00000000",
                              "0 1 0 001 000000 00 0 1 000000 000000 0 0000 0 100 1 0",
                              "0 1 0 001 000000 00 0 1 000000 000000 0 0000 0 001 100 1 0",
                              "0 1 0 001 000000 00 0 1 000000 000000 0 0000 1 0 0001 0 11111 0"})
        reject(state, pack(fields), 1, true, 2048, true);
}
} // namespace

int main() try {
    motion();
    levels_and_clock();
    boundaries();
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

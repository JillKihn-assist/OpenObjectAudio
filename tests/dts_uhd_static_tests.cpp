// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/uhd_static.hpp"
#include "fixtures/dts_audio.hpp"

#include <array>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using namespace ooa;
using dts_fixture::Bits;

void check(bool pass, int line) {
    if (!pass) throw std::runtime_error("DTS-UHD L&D test at line " + std::to_string(line));
}
#define CHECK(expr) check((expr), __LINE__)

DtsUhdStaticMetadata parse(std::span<const std::uint8_t> bytes, bool first_only = false) {
    DtsUhdStaticMetadata out;
    dts::read_static_parameters(bytes, out, first_only);
    return out;
}

std::string_view failure(std::span<const std::uint8_t> bytes, bool first_only = false) {
    try {
        parse(bytes, first_only);
    } catch (std::string_view error) {
        return error;
    }
    return {};
}

void nominal() {
    // Presentation, dialogue and dialogue-free mix in Table 7-9 order.
    constexpr std::uint8_t bytes[]{0xc0, 0x4a, 0xbf, 0xc0};
    const auto preview = parse(std::span(bytes).first(3), true);
    CHECK(preview.nominal && preview.measurement_count == 3 && preview.measurements.size() == 1);
    CHECK((preview.measurements[0] == DtsUhdMeasurement{0, 1, 1, -40}));
    const auto full = parse(bytes);
    CHECK(full.measurements.size() == 3 && !full.offline.has_value());
    CHECK(full.measurements[0] == preview.measurements[0]);
    CHECK((full.measurements[1] == DtsUhdMeasurement{10, 2, 2, -30}));
    CHECK((full.measurements[2] == DtsUhdMeasurement{63, 3, 3, 0}));
    for (const auto& profile : full.profiles) CHECK(profile == DtsUhdDrcProfile{});
}

void extended() {
    // Sixteen measurement sets exercise the four-bit count and type fields.
    // The final extended asset values are reserved and travel as raw indices.
    Bits block;
    block.put(5, 15);
    for (unsigned i = 0; i < 16; ++i) {
        block.put(6, 16 + i); block.put(5, i ? 16 + i : 1); block.put(4, i);
    }
    block.put(1, 1); // Offline.
    block.put(6, 0b100000); // Low: explicit no compression.
    block.put(2, 1); // Medium: smoothing only.
    constexpr std::array codes{57u, 41u, 58u, 59u, 4u, 7u};
    for (auto code : codes) block.put(6, code);
    block.put(6, 0b111101); // High: preset 14 and smoothing.
    for (auto code : {39u, 57u, 20u, 63u, 63u, 0u}) block.put(6, code);
    const auto preview = parse(std::span(block.data).first(3), true);
    CHECK(!preview.nominal && preview.measurement_count == 16 && preview.measurements.size() == 1);
    CHECK(!preview.offline.has_value());
    CHECK((preview.measurements[0] == DtsUhdMeasurement{16, 1, 0, -27}));
    for (const auto& profile : preview.profiles) CHECK(profile == DtsUhdDrcProfile{});
    CHECK(failure(std::span(block.data).first(2), true) == "short_dts_uhd_static_metadata");
    for (std::size_t i = 0; i < block.data.size(); ++i)
        CHECK(failure(std::span(block.data).first(i)) == "short_dts_uhd_static_metadata");

    block.data.push_back(0xff); // Unused bits may extend past the final profile.
    const auto full = parse(block.data);
    CHECK(!full.nominal && full.offline == true && full.measurement_count == 16 && full.measurements.size() == 16);
    CHECK(full.measurements.front() == preview.measurements.front());
    for (unsigned i = 1; i < 16; ++i)
        CHECK((full.measurements[i] == DtsUhdMeasurement{16 + i, 16 + i, i, -27 + 0.25 * i}));
    const auto& [low, medium, high] = full.profiles;
    CHECK(low.curve_index == 0 && !low.smoothing_codes);
    CHECK(!medium.curve_index && medium.smoothing_codes == codes);
    CHECK((medium.smoothing_parameters == std::array{9.0, 85.0, 750.0, 1600.0, 1 / 0.6309574, 0.4731513}));
    CHECK(high.curve_index == 14 && high.smoothing_codes);
    CHECK((high.smoothing_parameters == std::array{7.8, 90.0, 100.0, 2000.0, 1000.0, 1.0}));

    // One extended measurement with the offline flag explicitly clear.
    constexpr std::uint8_t online[]{0x03, 0x81, 0x20, 0};
    const auto single = parse(online);
    CHECK(single.offline == false && single.measurement_count == 1 && single.measurements.size() == 1);
    CHECK((single.measurements[0] == DtsUhdMeasurement{28, 1, 2, -24}));
}

void curves() {
    const auto block = [](unsigned code) {
        Bits bits;
        bits.put(8, 0x9c); bits.put(2, 1); // Single nominal measurement, -24 dB.
        bits.put(5, 31); bits.put(15, code); bits.put(1, 0);
        bits.put(2, 0); bits.put(6, 0b100010); // Absent middle, high preset 1.
        return bits.data;
    };
    struct Case {
        unsigned code;
        std::array<double, 7> parameters;
    };
    constexpr Case cases[]{
        {0, {0, 2, 0, 0, 0, 2, -5}},
        {5020, {2.5, 4, 8, 5, -10, 8, -25}},
        {22679, {25, 20, 20, 10, -20, 8, -30}},
    };
    for (const auto& [code, parameters] : cases) {
        const auto out = parse(block(code));
        CHECK(out.nominal && out.measurement_count == 1 && out.measurements.size() == 1);
        CHECK((out.measurements[0] == DtsUhdMeasurement{28, 1, 1, -24}));
        const auto& [low, medium, high] = out.profiles;
        CHECK(low.curve_index == 15 && low.curve_code == code && low.curve_parameters == parameters);
        CHECK(!medium.curve_index && high.curve_index == 1);
    }
    for (auto code : {22680u, 32767u}) {
        const auto bytes = block(code);
        CHECK(parse(bytes, true).measurements.size() == 1);
        CHECK(failure(bytes) == "invalid_dts_uhd_drc_curve");
    }
}

void full_mix() {
    // The full-mix form starts at the first loudness code. Its final profile
    // can share a byte with the representation and speaker mask fields.
    const auto payload = [](Bits& bits) {
        bits.put(6, 28); bits.put(2, 2);
        bits.put(5, 31); bits.put(15, 5020); bits.put(1, 1);
        for (auto code : {57u, 41u, 58u, 59u, 4u, 7u}) bits.put(6, code);
        bits.put(2, 0); bits.put(6, 0b111010);
    };
    Bits general;
    general.put(2, 2); // Nominal description, one measurement.
    payload(general);
    const auto expected = parse(general.data);
    for (unsigned offset = 0; offset < 8; ++offset) {
        Bits record;
        record.put(offset, 0xff);
        payload(record);
        const auto end = record.count;
        record.put(3, 0); record.put(4, 14); record.put(16, 0x084b);
        BitReader bits(record.data);
        CHECK(bits.skip(offset));
        const auto out = dts::read_full_mix_parameters(bits);
        CHECK(out.presentation_index == 0 && out.packet_count == 1 && out.packets_received == 1);
        CHECK(out.packet_bytes == 0 && out.complete && out.update && !out.reused);
        CHECK(out.nominal && out.measurement_count == 1 && !out.offline.has_value());
        CHECK(out.measurements == expected.measurements && out.profiles == expected.profiles);
        CHECK(bits.position() == end);
        std::uint64_t value;
        CHECK(bits.read(3, value) && value == 0);
        CHECK(bits.read(4, value) && value == 14);
        CHECK(bits.read(16, value) && value == 0x084b);
    }

    BitReader full(general.data);
    CHECK(full.skip(2));
    for (unsigned n = 0; n < general.count - 2; ++n) {
        auto cut = full;
        CHECK(cut.limit(n));
        try {
            (void)dts::read_full_mix_parameters(cut);
            CHECK(false);
        } catch (std::string_view error) {
            CHECK(error == "short_dts_uhd_static_metadata");
        }
    }
}

} // namespace

int main() try {
    nominal();
    extended();
    curves();
    full_mix();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
}

// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_probe.hpp>

#include <algorithm>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Bytes = std::span<const std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Generated with the polynomial division fixtures in truehd_probe.py.
// One substream, restart at 65520. The opaque audio body is intentionally minimal.
constexpr std::uint8_t major_unit[]{
    0xd0, 0x1b, 0x02, 0xdf, 0xf8, 0x72, 0x6f, 0xba, 0x00, 0x07, 0x80, 0x0f, 0xb7, 0x52, 0x00, 0x00,
    0x00, 0x00, 0x8c, 0x7f, 0x10, 0x14, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4c, 0xa0,
    0x20, 0x0a, 0xf1, 0xea, 0xff, 0xf0, 0x01, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x02, 0xa2, 0x80, 0x8c, 0x01};
constexpr std::uint8_t minor_unit[]{0xe0, 0x05, 0x02, 0xdf, 0x60, 0x02, 0x12, 0x34, 0x8f, 0x92};

void chunked(Bytes input, std::size_t chunk) {
    TruehdProbe probe;
    std::size_t count = 0;
    while (!input.empty()) {
        const auto bytes = input.first(std::min(chunk, input.size()));
        const auto result = probe.push(bytes);
        CHECK(result.consumed_bytes > 0 && result.consumed_bytes <= bytes.size());
        input = input.subspan(result.consumed_bytes);
        if (result.status == TruehdStatus::need_input) {
            CHECK(result.consumed_bytes == bytes.size());
            continue;
        }
        CHECK(result.status == TruehdStatus::unit_ready);
        CHECK(result.unit.major == (count == 0));
        CHECK(result.byte_offset == (count ? sizeof(major_unit) : 0));
        CHECK(result.unit.output_sample == 65520 + 40 * count);
        const auto expected = count ? Bytes(minor_unit).subspan(6, 2) : Bytes(major_unit).subspan(34, 18);
        CHECK(std::ranges::equal(result.unit.segments[0], expected));
        CHECK(probe.presentations().masks[3] == 0);
        ++count;
    }
    CHECK(count == 2);
    CHECK(probe.finish().status == TruehdStatus::end);
    CHECK(probe.finish().byte_offset == sizeof(major_unit) + sizeof(minor_unit));
    CHECK(probe.push(major_unit).status == TruehdStatus::error);
}

void lifecycle() {
    TruehdProbe probe;
    for (std::size_t i = 1; i < sizeof(major_unit); ++i) {
        probe.reset();
        CHECK(probe.push(Bytes(major_unit).first(i)).status == TruehdStatus::need_input);
        CHECK(probe.finish().status == TruehdStatus::error);
        CHECK(probe.push(major_unit).consumed_bytes == 0);
    }
    probe.reset();
    CHECK(probe.push(major_unit).status == TruehdStatus::unit_ready);
    CHECK(probe.push({}).status == TruehdStatus::need_input);
    CHECK(probe.push(Bytes(minor_unit).first(1)).status == TruehdStatus::need_input);
    CHECK(probe.finish().byte_offset == sizeof(major_unit));
    CHECK(probe.finish().status == TruehdStatus::error);
    probe.reset();
    CHECK(probe.presentations().substreams == 0);
    CHECK(probe.push(minor_unit).status == TruehdStatus::error);
    CHECK(probe.push(major_unit).consumed_bytes == 0);
    probe.reset();
    CHECK(probe.push(major_unit).unit.output_sample == 65520);
}
} // namespace

int main() try {
    std::vector<std::uint8_t> stream(std::begin(major_unit), std::end(major_unit));
    stream.insert(stream.end(), std::begin(minor_unit), std::end(minor_unit));
    for (std::size_t n = 1; n <= stream.size(); ++n) chunked(stream, n);
    lifecycle();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

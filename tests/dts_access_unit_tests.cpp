// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_access_unit.hpp>

#include "fixtures/dts_audio.hpp"

#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using View = std::span<const std::uint8_t>;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void check_boundary(View bytes, unsigned core_bytes, unsigned exss_offset) {
    for (std::size_t i = 0; i <= bytes.size(); ++i) {
        const auto result = inspect_dts_access_unit(bytes.first(i));
        CHECK(result.status == DtsProbeStatus::need_more && result.required_bytes > i);
        CHECK(!result.consumed_bytes && !result.has_core() && !result.has_hd());
    }
    const auto unit = inspect_dts_access_unit(bytes, true);
    CHECK(unit.status == DtsProbeStatus::frame_ready && unit.consumed_bytes == bytes.size());
    CHECK(unit.core.frame_bytes == core_bytes && unit.exss_offset == exss_offset);
    if (core_bytes) CHECK(unit.core.bytes.data() == bytes.data() && unit.core.samples == 512);
    CHECK(unit.has_hd() == (bytes.size() != core_bytes));
    if (unit.has_hd()) {
        CHECK(unit.hd.byte_count + exss_offset == bytes.size());
        CHECK(unit.hd.duration_samples == 512 && unit.hd.reference_clock == 48000);
    }
}

void rejected(View bytes, unsigned offset) {
    const auto result = inspect_dts_access_unit(bytes, true);
    CHECK(result.status == DtsProbeStatus::error && !result.error.empty());
    CHECK(result.byte_offset == offset && !result.consumed_bytes);
}

void joined() {
    const auto hd = exss(2, 16, true);
    for (unsigned size = 189; size <= 192; ++size) {
        auto joined = core(size);
        joined.resize(192);
        joined.insert(joined.end(), hd.begin(), hd.end());
        check_boundary(joined, size, 192);
        rejected(View(joined).first(joined.size() - 1), 192);
        joined[192 + 34] ^= 1; // ExSS CRC
        rejected(joined, 192);
    }
    auto unaligned = core(191);
    unaligned.insert(unaligned.end(), hd.begin(), hd.end());
    rejected(unaligned, 191);
    auto padding = core(189);
    padding.insert(padding.end(), {0, 1, 0});
    padding.insert(padding.end(), hd.begin(), hd.end());
    rejected(padding, 189);
    auto mismatched = core();
    const auto longer = exss(2, 16, true, true, 1024);
    mismatched.insert(mismatched.end(), longer.begin(), longer.end());
    rejected(mismatched, 192);
}

void stream() {
    CHECK(inspect_dts_access_unit({}, true).status == DtsProbeStatus::end);
    const auto first = core();
    check_boundary(first, 192, 0);
    const auto standalone = exss();
    check_boundary(standalone, 0, 0);
    auto data = first;
    data.insert(data.end(), first.begin(), first.end());
    const auto extension = exss(2, 16, true);
    data.insert(data.end(), extension.begin(), extension.end());
    data.insert(data.end(), standalone.begin(), standalone.end());
    const auto a = inspect_dts_access_unit(data);
    CHECK(a.consumed_bytes == first.size() && !a.has_hd());
    const auto rest = View(data).subspan(a.consumed_bytes);
    const auto b = inspect_dts_access_unit(rest);
    CHECK(b.has_core() && b.has_hd() && b.consumed_bytes == first.size() + extension.size());
    const auto c = inspect_dts_access_unit(rest.subspan(b.consumed_bytes), true);
    CHECK(!c.has_core() && c.has_hd() && c.consumed_bytes == standalone.size());

    auto multi = standalone;
    multi.insert(multi.end(), {0x64, 0x58, 0x20, 0x25, 0, 0x40});
    rejected(multi, static_cast<unsigned>(standalone.size()));
}
} // namespace

int main() {
    joined();
    stream();
}

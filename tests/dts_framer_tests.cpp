// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/framer.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
using namespace dts_fixture;
using ooa::dts::Framer;
using Status = ooa::DtsProbeStatus;
using View = std::span<const std::uint8_t>;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

Bytes joined(unsigned size) {
    auto data = core(size);
    data.resize(192);
    const auto hd = exss(2, 16, true);
    data.insert(data.end(), hd.begin(), hd.end());
    return data;
}

void stream(const std::vector<Bytes>& units, std::size_t chunk) {
    Bytes input;
    for (const auto& unit : units) input.insert(input.end(), unit.begin(), unit.end());
    Framer framer;
    std::size_t next{}, accepted{}, offset{};
    const auto check_unit = [&](const Framer::Result& result) {
        CHECK(result.status == Status::frame_ready && result.error.empty());
        CHECK(result.byte_offset == offset && next < units.size());
        CHECK(std::ranges::equal(result.unit, units[next++]));
        offset += result.unit.size();
        CHECK(accepted >= offset && accepted - offset <= 6);
    };
    while (accepted < input.size()) {
        auto bytes = std::span(input).subspan(accepted, std::min(chunk, input.size() - accepted));
        while (!bytes.empty()) {
            const auto result = framer.push(bytes);
            CHECK(result.consumed_bytes && result.consumed_bytes <= bytes.size());
            // Immediately reuse the caller's storage, including saved lookahead.
            std::ranges::fill(bytes.first(result.consumed_bytes), 0);
            accepted += result.consumed_bytes;
            bytes = bytes.subspan(result.consumed_bytes);
            if (result.status == Status::need_more) {
                CHECK(bytes.empty() && result.unit.empty() && result.byte_offset == offset);
            } else {
                check_unit(result);
            }
        }
    }
    CHECK(next + 1 == units.size());
    const auto last = framer.finish();
    CHECK(!last.consumed_bytes);
    check_unit(last);
    CHECK(offset == input.size());
    const auto end = framer.finish();
    CHECK(end.status == Status::end && end.byte_offset == input.size() && end.unit.empty());
    const auto closed = framer.push(input);
    CHECK(closed.status == Status::error && !closed.consumed_bytes);
    CHECK(framer.finish().status == Status::end);
}

void reject(const Bytes& tail, std::size_t relative, std::string_view reason) {
    const auto first = exss();
    auto input = first;
    input.insert(input.end(), tail.begin(), tail.end());
    Framer framer;
    auto result = framer.push(input);
    const auto rest = View(input).subspan(result.consumed_bytes);
    if (result.status == Status::need_more) {
        CHECK(rest.empty());
        result = framer.finish();
    }
    CHECK(result.status == Status::frame_ready && std::ranges::equal(result.unit, first));
    result = rest.empty() ? framer.finish() : framer.push(rest);
    if (result.status == Status::need_more) result = framer.finish();
    CHECK(result.status == Status::error && result.error == reason && result.unit.empty());
    CHECK(result.byte_offset == first.size() + relative);
    for (const auto retry : {framer.push(first), framer.finish()}) {
        CHECK(retry.status == Status::error && retry.error == reason && !retry.consumed_bytes);
        CHECK(retry.byte_offset == result.byte_offset);
    }
    framer.reset();
    CHECK(framer.push(first).status == Status::need_more);
    const auto recovered = framer.finish();
    CHECK(recovered.byte_offset == 0 && std::ranges::equal(recovered.unit, first));
}

void boundaries() {
    Framer framer;
    CHECK(framer.push({}).status == Status::need_more);
    CHECK(framer.finish().status == Status::end);
    framer.reset();
    auto truncated = core();
    truncated.pop_back();
    CHECK(framer.push(truncated).status == Status::need_more);
    framer.reset();
    CHECK(framer.finish().status == Status::end);

    reject(truncated, 0, "truncated_dts_frame");
    reject({0x64, 0x58}, 0, "truncated_dts_sync");
    reject({0x64, 0x58, 0x20, 0x25, 0}, 0, "truncated_dts_exss");
    auto padding = core(189);
    padding.push_back(0);
    reject(padding, 189, "truncated_dts_alignment");
    padding.insert(padding.end(), {1, 0});
    reject(padding, 189, "invalid_dts_alignment");
    auto combined = joined(189);
    combined.pop_back();
    reject(combined, 192, "truncated_dts_exss");
    auto multi = exss();
    const auto size = multi.size();
    multi.insert(multi.end(), {0x64, 0x58, 0x20, 0x25, 0, 0x40});
    reject(multi, size, "unsupported_multiple_dts_exss");
}
} // namespace

int main() {
    const std::vector<Bytes> mixed{
        core(), joined(189), exss(), exss(), joined(190), joined(191), joined(192), core(191)};
    for (auto chunk : {1U, 5U, 191U, 192U, 193U, 4096U, 65536U}) stream(mixed, chunk);
    stream({core(16384)}, 1);
    stream({joined(189)}, 1);
    stream({exss()}, 1);
    boundaries();
}

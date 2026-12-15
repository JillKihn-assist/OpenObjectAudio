// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>
#include "fixtures/dts_mode1.hpp"
#include "fixtures/dts_xll_buffer.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <memory>

namespace {
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)
using namespace dts_fixture;
ooa_api_v1 api{};
using Reader = std::unique_ptr<ooa_dts_reader, decltype(api.dts_destroy)>;
using Frame = std::unique_ptr<ooa_frame, decltype(api.frame_release)>;
constexpr uint64_t origin = UINT64_C(0x100000079);
constexpr int64_t start = -715;

Reader open_reader(unsigned presentation, unsigned mode = OOA_ACCESS_UNIT) {
    ooa_dts_config cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.input_mode = mode;
    cfg.presentation = presentation;
    cfg.epoch = 11;
    cfg.start_sample = start;
    cfg.source_byte_offset = origin;
    ooa_dts_reader* reader{};
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK);
    return {reader, api.dts_destroy};
}

Reader snapshot(const Reader& source, uint64_t epoch) {
    ooa_dts_reader* copy{};
    CHECK(api.dts_clone(source.get(), epoch, &copy) == OOA_OK);
    return {copy, api.dts_destroy};
}

Frame packet(const Reader& reader, pbr::View bytes) {
    ooa_frame* out{};
    uint32_t used{};
    CHECK(api.dts_push(reader.get(), bytes.data(), static_cast<uint32_t>(bytes.size()), &used, &out) == OOA_OK);
    CHECK(out && used == bytes.size());
    return {out, api.frame_release};
}

void preroll(const Reader& reader, const Bytes& bytes) {
    CHECK(api.dts_preroll(reader.get(), bytes.data(), static_cast<uint32_t>(bytes.size())) == OOA_OK);
}

Frame next(const Reader& reader, pbr::View& bytes) {
    ooa_frame* frame{};
    while (!bytes.empty()) {
        const auto n = static_cast<uint32_t>(std::min<size_t>(137, bytes.size()));
        uint32_t used{};
        const auto status = api.dts_push(reader.get(), bytes.data(), n, &used, &frame);
        CHECK(used <= n);
        bytes = bytes.subspan(used);
        if (status == OOA_OK && frame) return {frame, api.frame_release};
        CHECK(status == OOA_NEED_INPUT && used == n && !frame);
    }
    CHECK(api.dts_finish(reader.get(), &frame) == OOA_OK && frame);
    return {frame, api.frame_release};
}

template<class View, class Fn, class... Args>
View view(const Frame& frame, Fn get, Args... args) {
    View value{};
    value.struct_size = sizeof(value);
    CHECK(get(frame.get(), args..., &value) == OOA_OK);
    return value;
}

std::span<const float> plane(const Frame& frame, unsigned index) {
    const auto signal = view<ooa_signal_view>(frame, api.frame_signal, index);
    CHECK(signal.samples && signal.sample_stride == 1 && signal.sample_count == 512);
    return {signal.samples, 512};
}

void compare(const Frame& frame, const Frame& reference, uint64_t epoch, uint32_t au,
             uint64_t byte, size_t size, bool fallback = false) {
    const auto info = view<ooa_frame_info>(frame, api.frame_info);
    const auto ref = view<ooa_frame_info>(reference, api.frame_info);
    CHECK(info.epoch == epoch && info.access_unit == au && info.sequence == au);
    CHECK(info.sample_rate == 48000 && info.sample_count == 512 && info.start_sample == start + 512 * au);
    CHECK(info.source_known && info.source_byte_offset == byte);
    CHECK(info.scene_bound && info.intent == ref.intent && info.signal_count == ref.signal_count);
    CHECK(info.element_count == ref.element_count && info.update_count == ref.update_count);
    const auto dts = view<ooa_dts_info>(frame, api.dts_frame_info);
    CHECK(dts.access_unit_bytes == size && dts.compatibility_fallback == fallback);
    CHECK(dts.profile == (fallback ? OOA_DTS_CORE : OOA_DTS_HD_MA));
    const auto bed = view<ooa_element_view>(frame, api.frame_element, 0);
    const auto ref_bed = view<ooa_element_view>(reference, api.frame_element, 0);
    CHECK(bed.signal_count == ref_bed.signal_count && bed.signal_count + info.update_count == info.signal_count);
    for (unsigned c = 0; c < info.signal_count; ++c) {
        const auto signal = view<ooa_signal_view>(frame, api.frame_signal, c);
        CHECK(signal.signal_id == view<ooa_signal_view>(reference, api.frame_signal, c).signal_id);
        CHECK(std::ranges::equal(plane(frame, c), plane(reference, c)));
        if (c < bed.signal_count) CHECK(bed.signal_ids[c] == signal.signal_id);
    }
    if (fallback) {
        CHECK(info.signal_count == 6 && !info.update_count && !dts.standard_heights && !dts.active_ids[0]);
        CHECK(std::ranges::any_of(plane(frame, 2), [](float x) { return x != 0; }));
    }
    for (unsigned j = 0; j < info.update_count; ++j) {
        const auto update = view<ooa_update_view>(frame, api.frame_update, j);
        const auto expected = view<ooa_update_view>(reference, api.frame_update, j);
        CHECK(update.element_id == expected.element_id && update.absolute_time_known);
        CHECK(update.begin_sample == info.start_sample && update.end_sample == info.start_sample);
        const auto a = update.first.position, b = expected.first.position;
        CHECK(a.x == b.x && a.y == b.y && a.z == b.z);
    }
}

std::vector<Bytes> programme() {
    std::vector<Bytes> units;
    for (unsigned i = 0; i < 4; ++i) {
        // Keep the same initial point positions in the ordinary stream
        // so the first buffered AU needs no preceding object ramp.
        const auto tail = mode1::tail(5, i ? i % 2 : 1, 58, mode1::Mapping::mixed);
        auto& au = units.emplace_back(mode1::packet(tail, i % 2 != 0));
        const auto base = core(192, true, 5 + 4 * i);
        std::ranges::copy(base, au.begin());
    }
    return units;
}

void exercise(unsigned presentation, const std::vector<Bytes>& ordinary, size_t prefix) {
    auto buffered = pbr::split(ordinary, 8, prefix);
    auto continuous = open_reader(presentation);
    auto core_only = open_reader(OOA_DTS_NATIVE_CORE_V1);
    auto reader = open_reader(presentation);
    const auto first = packet(reader, buffered[0]);
    auto resumed = snapshot(reader, 12);
    std::vector<Frame> references;
    uint64_t offset = origin;
    for (unsigned i = 0; i < ordinary.size(); ++i) {
        const auto core_frame = packet(core_only, pbr::carrier(ordinary[i]));
        const auto& ref = references.emplace_back(packet(continuous, ordinary[i]));
        const auto size = buffered[i].size();
        if (i == 0) {
            compare(first, core_frame, 11, 0, offset, size, true);
        } else {
            const auto current = packet(reader, buffered[i]);
            compare(current, ref, 11, i, offset, size);
            compare(packet(resumed, buffered[i]), ref, 12, i, offset, size);
            if (presentation == OOA_DTS_NATIVE_HD_OBJECTS_V1) {
                const auto dts = view<ooa_dts_info>(current, api.dts_frame_info);
                CHECK(dts.standard_heights && dts.active_ids[0] == 31 && dts.hd_position_mask == 0x12);
                CHECK(dts.hd_au_flags == (i % 2 ? OOA_DTS_HD_CORE_RESIDUAL : 0u));
                const auto object = plane(current, 16);
                for (unsigned n = 0; n < 512; ++n)
                    CHECK(object[n] * 0x1p23f == mode1::sample(4, n, i % 2));
            } else {
                const auto centre = plane(current, 2), base = plane(core_frame, 2);
                for (unsigned n = 0; n < 512; ++n)
                    CHECK(centre[n] * 0x1p23f == sample(0, n) + (i % 2 ? base[n] * 0x1p23f : 0));
            }
        }
        offset += size;
    }
    ooa_frame* out{};
    CHECK(api.dts_finish(reader.get(), &out) == OOA_END && !out);

    // A checkpoint contains both the delayed XLL prefix from preroll
    // and the incomplete next carrier accepted by the byte-stream framer.
    auto seek = open_reader(presentation, OOA_BYTE_STREAM);
    preroll(seek, buffered[0]);
    // Hosts can reuse both input buffers as soon as their bytes are consumed.
    std::ranges::fill(buffered[0], 0);
    Bytes bytes;
    for (unsigned i = 1; i < buffered.size(); ++i) mode1::append(bytes, buffered[i]);
    uint32_t used{};
    CHECK(api.dts_push(seek.get(), bytes.data(), 300, &used, &out) == OOA_NEED_INPUT && used == 300);
    std::fill_n(bytes.begin(), used, 0);
    auto branch = snapshot(seek, 13);
    CHECK(api.dts_reset(seek.get(), 14, start, origin) == OOA_OK);
    pbr::View fresh = ordinary[0];
    compare(next(seek, fresh), references[0], 14, 0, origin, ordinary[0].size());
    seek.reset();
    auto remaining = pbr::View(bytes).subspan(used);
    offset = origin;
    for (unsigned i = 1; i < buffered.size(); ++i) {
        compare(next(branch, remaining), references[i], 13, i - 1, offset, buffered[i].size());
        offset += buffered[i].size();
    }
    CHECK(remaining.empty() && api.dts_finish(branch.get(), &out) == OOA_END && !out);
}

// The old stream leaves a different position target and an unfinished
// next frame. A stream-ID change resets both while Core stays continuous.
void switch_stream(const std::vector<Bytes>& ordinary) {
    const auto old = pbr::payload(ordinary[2]);
    Bytes payload(old.begin(), old.end());
    payload.insert(payload.end(), old.begin(), old.begin() + 32);
    const auto lead = pbr::packet(pbr::carrier(ordinary[0]), payload);
    const auto fresh = pbr::payload(ordinary[3]);
    const auto change = pbr::packet(pbr::carrier(ordinary[1]), fresh.first(512), {.delay = 1, .id = 4});
    const auto tail = pbr::packet(pbr::carrier(ordinary[3]), fresh.subspan(512),
                                  {.static_fields = false, .sync = false, .id = 4});
    auto reader = open_reader(OOA_DTS_NATIVE_HD_OBJECTS_V1);
    auto base = open_reader(OOA_DTS_NATIVE_CORE_V1);
    auto expected = open_reader(OOA_DTS_NATIVE_HD_OBJECTS_V1);
    preroll(base, ordinary[0]);
    preroll(expected, ordinary[0]);
    preroll(expected, ordinary[1]);
    const auto first = packet(reader, lead);
    CHECK(view<ooa_update_view>(first, api.frame_update, 4).first.position.z > 0.2);
    compare(packet(reader, change), packet(base, ordinary[1]), 11, 1, origin + lead.size(), change.size(), true);
    compare(packet(reader, tail), packet(expected, ordinary[3]), 11, 2,
            origin + lead.size() + change.size(), tail.size());
}

void transition_at_eof(const std::vector<Bytes>& ordinary) {
    const auto reader = open_reader(OOA_DTS_NATIVE_HD_OBJECTS_V1);
    const auto base = open_reader(OOA_DTS_NATIVE_CORE_V1);
    const auto current = pbr::packet(pbr::carrier(ordinary[1]), pbr::payload(ordinary[1]), {.id = 1});
    packet(reader, ordinary[0]);
    preroll(base, ordinary[0]);
    compare(packet(reader, current), packet(base, current), 11, 1,
            origin + ordinary[0].size(), current.size(), true);
    ooa_frame* out{};
    CHECK(api.dts_finish(reader.get(), &out) == OOA_END && !out);

    CHECK(api.dts_reset(reader.get(), 13, 0, 0) == OOA_OK);
    const auto delayed = pbr::split(ordinary);
    packet(reader, delayed.front());
    CHECK(api.dts_finish(reader.get(), &out) == OOA_TRUNCATED && !out);
}

void fixed_heights() {
    auto au = core(192, true);
    mode1::append(au, exss(8, 24, true, true, 512, true, Heights::original));
    const std::array units{au, au};
    const auto split = pbr::split(units);
    const auto reader = open_reader(OOA_DTS_NATIVE_FIXED_HEIGHTS_V1);
    uint32_t used{};
    ooa_frame* out{};
    CHECK(api.dts_push(reader.get(), split[0].data(), static_cast<uint32_t>(split[0].size()), &used, &out)
          == OOA_UNSUPPORTED && !out);
    CHECK(api.dts_reset(reader.get(), 15, start, origin) == OOA_OK);
    preroll(reader, split[0]);
    const auto ordinary = open_reader(OOA_DTS_NATIVE_FIXED_HEIGHTS_V1);
    compare(packet(reader, split[1]), packet(ordinary, au), 15, 0, origin, split[1].size());
}
} // namespace

int main() try {
    CHECK(ooa_get_api(1, 18, sizeof(api), &api) == OOA_OK);
    const auto source = programme();
    exercise(OOA_DTS_NATIVE_XLL_CORE_V1, source, 8);
    exercise(OOA_DTS_NATIVE_HD_OBJECTS_V1, source, pbr::payload(source[1]).size() - 20);
    switch_stream(source);
    transition_at_eof(source);
    fixed_heights();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

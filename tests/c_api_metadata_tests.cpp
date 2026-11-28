// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>
#include "fixtures/ffmpeg/mono_frame.hpp"
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <span>
#include <vector>

#define CHECK(expr)                                                                                            \
    do {                                                                                                       \
        if (!(expr)) {                                                                                         \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #expr);                                                 \
            std::abort();                                                                                      \
        }                                                                                                      \
    } while (false)

namespace {
using Bytes = std::vector<uint8_t>;
// One dynamic slot, two inactive object elements. Their block factors are
// [0,2] and [1,2], with a tie at sample 64 and zero-duration ramps.
constexpr uint8_t oamd[]{0x01, 0x08, 0x4c, 0x08, 0x00, 0x46, 0x80, 0x26, 0x04, 0x10, 0x23, 0x40};

Bytes access_unit(uint32_t id, std::span<const uint8_t> payload, std::optional<uint32_t> onset,
                  std::optional<uint32_t> duration) {
    // One TS 102 366 Annex H container, with explicit discard policy.
    Bytes emdf{0x58, 0x38, 0, 0};
    int bit = 32;
    auto put = [&](uint32_t value, int width) {
        emdf.resize((bit + width + 7) / 8);
        eac3_fixture::write(emdf, bit, width, value);
        bit += width;
    };
    put(0, 5);
    put(id, 5);
    put(onset.has_value(), 1);
    if (onset) {
        put(*onset, 11);
        put(0, 1);
    }
    put(duration.has_value(), 1);
    if (duration) {
        put(*duration, 11);
        put(0, 1);
    }
    put(0, 2);
    put(1, 1); // No group or codec data, discard_unknown.
    put(payload.size(), 8);
    put(0, 1);
    for (auto byte : payload)
        put(byte, 8);
    put(0, 5);
    put(1, 2);
    put(0, 2);
    put(0, 8); // Terminator, 8-bit primary protection.
    eac3_fixture::write(emdf, 16, 16, emdf.size() - 4);
    const auto group = eac3_fixture::mono_frame(2, false, false).bytes;
    auto au = group;
    eac3_fixture::put_auxiliary_data(au, emdf);
    au.insert(au.end(), group.begin(), group.end());
    au.insert(au.end(), group.begin(), group.end());
    return au;
}

ooa_frame* inspect(const ooa_api_v1& a, const Bytes& au, uint32_t policy = OOA_CLIP_ENCODED_DOWNMIX) {
    ooa_decoder_config cfg{sizeof(cfg)};
    cfg.clip_policy = policy;
    ooa_decoder* d{};
    CHECK(a.decoder_create(&cfg, &d) == OOA_OK);
    ooa_input input{};
    input.struct_size = sizeof(input);
    input.bytes = au.data();
    input.byte_count = au.size();
    input.offset_known = 1;
    input.source_byte_offset = 945;
    uint64_t used{};
    CHECK(a.decoder_push(d, &input, &used) == OOA_OK && used == au.size());
    ooa_frame* f{};
    CHECK(a.decoder_receive(d, &f) == OOA_CONFIG_CHANGED && !f);
    ooa_stream_config p{sizeof(p)};
    CHECK(a.decoder_pending_config(d, &p) == OOA_OK && a.decoder_accept_config(d, p.config_id, 0) == OOA_OK);
    CHECK(a.decoder_receive(d, &f) == OOA_OK && f);
    a.decoder_destroy(d);
    return f;
}

void encoded_source_marker(const ooa_api_v1& a, bool joc_supported) {
    const auto marked = eac3_fixture::mono_frame(6, false, false).bytes;
    const auto check_source = [&](const Bytes& bytes, bool type_a, bool with_metadata) {
        auto* f = inspect(a, bytes);
        ooa_frame_info info{sizeof(info)};
        CHECK(a.frame_info(f, &info) == OOA_OK && info.source_known && info.eac3_extension_type_a == type_a);
        CHECK(info.base_decoded && !info.signals_reconstructed && !info.scene_bound);
        CHECK(info.inspect_joc_source.known == with_metadata && info.inspect_oamd_source.known == with_metadata);
        CHECK(info.joc_decoded == (with_metadata && joc_supported) && info.oamd_decoded == with_metadata);
        CHECK(info.source_count == unsigned(with_metadata) && !info.filter_tail);
        CHECK(info.carrier_status == (with_metadata ? OOA_CARRIER_OK : OOA_CARRIER_MISSING_BOTH));
        a.frame_release(f);
    };
    const auto short_group = eac3_fixture::mono_frame(3, false, false).bytes;
    auto ordinary = short_group;
    ordinary.insert(ordinary.end(), short_group.begin(), short_group.end());
    check_source(ordinary, false, false);
    check_source(marked, true, false);
    check_source(eac3_fixture::mono_with_joc_oamd(), true, true);

    if (joc_supported) {
        ooa_decoder_config cfg{sizeof(cfg)};
        cfg.intent = OOA_COMPLETE_SCENE;
        ooa_decoder* decoder{};
        CHECK(a.decoder_create(&cfg, &decoder) == OOA_OK);
        ooa_input input{sizeof(input)};
        input.bytes = marked.data();
        input.byte_count = marked.size();
        uint64_t used{};
        CHECK(a.decoder_push(decoder, &input, &used) == OOA_OK && used == marked.size());
        ooa_frame* frame{};
        CHECK(a.decoder_receive(decoder, &frame) == OOA_BINDING_UNRESOLVED && !frame);
        ooa_diagnostic diagnostic{sizeof(diagnostic)};
        CHECK(a.decoder_diagnostic(decoder, &diagnostic) == OOA_OK && diagnostic.stage == OOA_STAGE_CARRIER &&
              diagnostic.detail == OOA_CARRIER_MISSING_BOTH && diagnostic.au_known && diagnostic.access_unit == 0);
        a.decoder_destroy(decoder);
    }
}

void check_payload(const ooa_api_v1& a, const ooa_frame* frame, const ooa_payload_location& location,
                   const Bytes& au, std::span<const uint8_t> payload) {
    CHECK(location.known && location.source_byte_offset == 945 && location.bit_count == 8 * payload.size());
    ooa_blob_view blob{sizeof(blob)};
    CHECK(a.frame_blob(frame, location.blob_index, &blob) == OOA_OK && blob.source_byte_offset == 945);
    CHECK(location.source_bit_offset >= blob.source_bit_offset);
    const auto relative = location.source_bit_offset - blob.source_bit_offset;
    CHECK(relative + location.bit_count <= blob.bit_count);
    for (size_t i = 0; i < location.bit_count; ++i) {
        const auto source = location.source_bit_offset + i;
        const auto expected = (payload[i / 8] >> (7 - i % 8)) & 1;
        CHECK(((au[source / 8] >> (7 - source % 8)) & 1) == expected);
        CHECK(((blob.bytes[(relative + i) / 8] >> (7 - (relative + i) % 8)) & 1) == expected);
    }
}
void timed_updates(const ooa_api_v1& a, std::optional<uint32_t> offset, std::optional<uint32_t> duration,
                   std::optional<int64_t> expected_end) {
    auto au = access_unit(11, oamd, offset, duration);
    auto* f = inspect(a, au);
    ooa_frame_info info{sizeof(info)};
    CHECK(a.frame_info(f, &info) == OOA_OK && info.sample_count == 512 && info.oamd_decoded &&
          !info.joc_decoded && !info.inspect_joc_source.known && info.update_count == 4 &&
          info.source_count == 1);
    check_payload(a, f, info.inspect_oamd_source, au, oamd);
    ooa_source_view source{sizeof(source)};
    CHECK(a.frame_source(f, 0, &source) == OOA_OK && source.applies_at_known &&
          source.applies_at == offset.value_or(0) && source.coverage_end_known == expected_end.has_value());
    if (expected_end)
        CHECK(source.coverage_end == *expected_end);
    const unsigned starts[]{0, 32, 64, 64}, elements[]{0, 1, 0, 1}, updates[]{0, 0, 1, 1};
    for (unsigned i = 0; i < 4; ++i) {
        ooa_update_view u{sizeof(u)};
        CHECK(a.frame_update(f, i, &u) == OOA_OK && u.begin_sample == source.applies_at + starts[i] &&
              u.native_element_index == elements[i] && u.native_update_index == updates[i] && u.native_state &&
              !u.effective_state && !u.element_id);
    }
    a.frame_release(f);
}
} // namespace
int main() {
    ooa_api_v1 a{};
    CHECK(ooa_get_api(1, 0, sizeof(a), &a) == OOA_OK);
    ooa_capability_query q{sizeof(q), OOA_CAP_DECODE};
    ooa_capability_info cap{sizeof(cap)};
    CHECK(a.query_capability(&q, &cap) == OOA_OK);
    if (!cap.supported)
        return 0;
    timed_updates(a, {}, {}, 512);
    timed_updates(a, 27, 1200, 1227);
    timed_updates(a, 600, {}, {});
    Bytes joc{0x00, 0x88, 0x00, 0x02, 0x02, 0x02, 0xb8, 0x0a, 0x80};
    eac3_fixture::write(joc, 12, 8, (5 << 5) | 17);
    auto au = access_unit(14, joc, {}, {});
    auto* frame = inspect(a, au, OOA_CLIP_ETSI_103420);
    ooa_frame_info info{sizeof(info)};
    q.feature = OOA_CAP_JOC;
    CHECK(a.query_capability(&q, &cap) == OOA_OK);
    encoded_source_marker(a, cap.supported);
    CHECK(a.frame_info(frame, &info) == OOA_OK && info.joc_decoded == cap.supported && !info.oamd_decoded &&
          !info.inspect_oamd_source.known && !info.inspect_joc_source.error_bit_known &&
          info.carrier_status == OOA_CARRIER_MISSING_OAMD);
    check_payload(a, frame, info.inspect_joc_source, au, joc);
    unsigned clip_records = 0;
    for (unsigned i = 0; i < info.gain_count; ++i) {
        ooa_gain_view gain{sizeof(gain)};
        CHECK(a.frame_gain(frame, i, &gain) == OOA_OK);
        if (gain.kind == OOA_GAIN_CLIP) {
            ++clip_records;
            CHECK(gain.raw_x == 5 && gain.raw_y == 17 && gain.policy == OOA_CLIP_ETSI_103420 &&
                  !gain.applied && !gain.ramp_known);
        }
    }
    CHECK(clip_records == cap.supported);
    a.frame_release(frame);
    const uint8_t bad[]{0xff, 0xff};
    for (unsigned id : {11u, 14u}) {
        auto au = access_unit(id, bad, {}, {});
        auto* f = inspect(a, au);
        ooa_frame_info info{sizeof(info)};
        CHECK(a.frame_info(f, &info) == OOA_OK);
        const auto& loc = id == 11 ? info.inspect_oamd_source : info.inspect_joc_source;
        check_payload(a, f, loc, au, bad);

        if (id == 11 || cap.supported)
            CHECK(loc.error_bit_known && loc.error_bit == loc.source_bit_offset);
        CHECK(id == 11 ? !info.inspect_joc_source.known : !info.inspect_oamd_source.known);
        a.frame_release(f);
    }
}

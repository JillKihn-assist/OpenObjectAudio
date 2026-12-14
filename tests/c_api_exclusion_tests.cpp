// SPDX-License-Identifier: Apache-2.0
// Exclusions of the ooa-eac3-joc-1 profile as a host sees them through ooa.h:
// the status decoder_receive returns and the stage, detail, location and
// backend fields of decoder_diagnostic.
//
//   c_api_exclusion_tests base ROOM  converted-from-AC-3 input and incomplete
//                                    units (needs OOA_CAP_DECODE)
//   c_api_exclusion_tests oamd ROOM  the session's mapping of OAMD problems
//                                    (needs OOA_CAP_JOC for complete scenes)
//
// ROOM is the self-made tests/c_api_room.ec3: one 432-byte, six-block E-AC-3
// syncframe (independent substream 0, 5.0) whose EMDF carries one JOC payload
// with two objects and one 128-bit OAMD payload. Every input below is derived
// from it, or from the syncframe generators of tests/fixtures/ffmpeg, as each
// case explains. A missing capability exits 77, which CTest reports as skipped.
#include <ooa/ooa.h>
// Library-internal C++ enumerations, only to name the detail and backend_*
// values that the diagnostic carries without public names.
#include <ffmpeg_eac3_decoder.hpp>
#include <ooa/eac3_access_unit.hpp>
#include <ooa/joc_scene_binding.hpp>
#include <ooa/oamd.hpp>

#include "fixtures/ffmpeg/mono_frame.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string_view>
#include <vector>

#define CHECK(expr)                                                                                            \
    do {                                                                                                       \
        if (!(expr)) {                                                                                         \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);                                    \
            std::abort();                                                                                      \
        }                                                                                                      \
    } while (false)

namespace {
using Bytes = std::vector<uint8_t>;
ooa_api_v1 api{};
// Source byte offset of the first unit, so that locations are checked in the
// host's coordinates rather than from zero.
constexpr uint64_t origin = 4096;

template <class E> int32_t value(E e) {
    return static_cast<int32_t>(e);
}

bool supports(uint32_t feature) {
    ooa_capability_query query{sizeof(query), feature};
    ooa_capability_info info{sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return info.supported;
}

Bytes read_file(const char* path) {
    std::ifstream file(path, std::ios::binary);
    Bytes bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(bytes.size() == 432);
    return bytes;
}

unsigned get_bits(const Bytes& bytes, uint64_t offset, int width) {
    unsigned v = 0;
    for (uint64_t at = offset; at < offset + uint64_t(width); ++at)
        v = v << 1 | ((bytes.at(at / 8) >> (7 - at % 8)) & 1);
    return v;
}
void put_bits(Bytes& bytes, uint64_t offset, int width, unsigned v) {
    eac3_fixture::write(bytes, static_cast<int>(offset), width, v);
}
// TS 102 366 E.1.2: strmtyp is the two bits after the syncword. CRC2 covers the
// whole syncframe, so every edited syncframe gets a new one.
Bytes with_stream_type(Bytes frame, unsigned type) {
    put_bits(frame, 16, 2, type);
    eac3_fixture::update_crc(frame);
    return frame;
}
Bytes concat(const Bytes& a, const Bytes& b) {
    auto out = a;
    out.insert(out.end(), b.begin(), b.end());
    return out;
}

struct Outcome {
    ooa_status status{};
    ooa_diagnostic diagnostic{sizeof(ooa_diagnostic)};
    unsigned configs{}, frames{};
};

// Feeds units (one per push in access-unit input, concatenated in byte-stream
// input) from source offset `origin`, accepts each configuration and releases
// each frame until END or the first failure of push or receive.
Outcome decode(const std::vector<Bytes>& units, uint32_t input_mode, uint32_t intent, uint32_t source = 0) {
    ooa_decoder_config config{sizeof(config)};
    config.input_mode = input_mode;
    config.intent = intent;
    config.presentation_source_id = source;
    ooa_decoder* decoder{};
    CHECK(api.decoder_create(&config, &decoder) == OOA_OK && decoder);
    Bytes stream;
    for (const auto& unit : units)
        stream.insert(stream.end(), unit.begin(), unit.end());
    Outcome out;
    uint64_t position = 0, epoch = 0;
    size_t next_unit = 0;
    bool finished = false;
    for (;;) {
        ooa_frame* frame{};
        auto status = api.decoder_receive(decoder, &frame);
        if (status == OOA_OK) {
            CHECK(frame);
            api.frame_release(frame);
            ++out.frames;
            continue;
        }
        CHECK(!frame);
        if (status == OOA_CONFIG_CHANGED) {
            ooa_stream_config pending{sizeof(pending)};
            CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK);
            epoch += out.configs != 0;
            CHECK(api.decoder_accept_config(decoder, pending.config_id, epoch) == OOA_OK);
            ++out.configs;
            continue;
        }
        if (status == OOA_NEED_INPUT && position < stream.size()) {
            const uint64_t size = input_mode == OOA_ACCESS_UNIT ? units[next_unit++].size() : stream.size() - position;
            ooa_input input{sizeof(input)};
            input.bytes = stream.data() + position;
            input.byte_count = size;
            input.epoch = epoch;
            input.offset_known = 1;
            input.source_byte_offset = origin + position;
            uint64_t used{};
            status = api.decoder_push(decoder, &input, &used);
            position += used;
            if (status == OOA_OK) {
                CHECK(used && (input_mode == OOA_BYTE_STREAM || used == size));
                continue;
            }
        } else if (status == OOA_NEED_INPUT && !finished) {
            CHECK(api.decoder_finish(decoder) == OOA_OK);
            finished = true;
            continue;
        }
        out.status = status;
        if (status != OOA_END)
            CHECK(api.decoder_diagnostic(decoder, &out.diagnostic) == OOA_OK && out.diagnostic.status == status);
        api.decoder_destroy(decoder);
        return out;
    }
}

struct Expected {
    ooa_status status;
    uint32_t stage;
    int32_t detail;
    uint64_t byte_offset, access_unit;
};
void check(const Outcome& o, const Expected& e) {
    const auto& d = o.diagnostic;
    if (o.status != e.status || d.stage != e.stage || d.detail != e.detail)
        std::fprintf(stderr, "status %d stage %u detail %d byte %llu au %llu\n", o.status, d.stage, d.detail,
                     (unsigned long long)d.source_byte_offset, (unsigned long long)d.access_unit);
    CHECK(o.status == e.status && d.stage == e.stage && d.detail == e.detail);
    CHECK(d.byte_known && d.source_byte_offset == e.byte_offset);
    CHECK(d.au_known && d.access_unit == e.access_unit);
    CHECK(d.message && std::string_view(d.message) == "Decoder stage failed");
}
// Rejections by the selected programme's base decoder carry its own reason.
void check_backend(const ooa_diagnostic& d, ooa::Eac3DecodeStatus status, int32_t detail) {
    CHECK(d.backend_known && d.backend_stage == uint32_t(value(ooa::Eac3DecodeStage::input)));
    CHECK(d.backend_status == uint32_t(value(status)) && d.backend_detail == detail);
}

ooa_access_unit_info probe(const Bytes& bytes, ooa_status expected) {
    ooa_probe_input in{sizeof(in)};
    in.bytes = bytes.data();
    in.byte_count = bytes.size();
    in.at_end = 1;
    ooa_access_unit_info info{sizeof(info)};
    CHECK(api.access_unit_probe(&in, &info) == expected);
    return info;
}

// The unedited unit decodes in either input mode, so each failure below
// comes from the edit that case describes.
void control(const Bytes& room, uint32_t intent, unsigned copies = 1) {
    std::vector<Bytes> units(copies, room);
    for (uint32_t mode : {OOA_ACCESS_UNIT, OOA_BYTE_STREAM}) {
        const auto o = decode(units, mode, intent);
        CHECK(o.status == OOA_END && o.configs == 1 && o.frames >= copies);
    }
}

// strmtyp 2 marks an independent substream converted from AC-3 (TS 102 366
// Annex E). The profile decodes only native E-AC-3 independent substreams.
void converted_from_ac3(const Bytes& room) {
    const auto converted = with_stream_type(room, 2);
    auto info = probe(converted, OOA_OK);
    CHECK(info.programme_count == 1 && info.programmes[0].stream_type == OOA_PROGRAMME_CONVERTED_FROM_AC3);
    for (uint32_t mode : {OOA_ACCESS_UNIT, OOA_BYTE_STREAM}) {
        const auto o = decode({converted}, mode, OOA_BASE_AUDIO);
        check(o, {OOA_UNSUPPORTED, OOA_STAGE_BASE, value(ooa::Eac3DecodeStatus::unsupported_substream), origin, 0});
        check_backend(o.diagnostic, ooa::Eac3DecodeStatus::unsupported_substream,
                      value(ooa::Eac3SubstreamIssue::converted_from_ac3));
        CHECK(o.configs == 0);
    }

    // The unit check accepts no dependent after a converted substream. The
    // dependent is the generator's six-block mono substream with a centre
    // channel map; after the unedited, native substream it is accepted.
    const auto dependent = eac3_fixture::mono_frame(6, false, false, true).bytes;
    info = probe(concat(room, dependent), OOA_OK);
    CHECK(info.programme_count == 1 && info.dependent_substreams == 1 && info.programmes[0].dependent_substreams == 1);
    const auto unit = concat(converted, dependent);
    CHECK(probe(unit, OOA_CORRUPT).error_byte_offset == converted.size());
    // The byte-stream framer groups the dependent with its unit; the base
    // decoder's unit check then rejects the order, as it does for a pushed unit.
    for (uint32_t mode : {OOA_ACCESS_UNIT, OOA_BYTE_STREAM}) {
        const auto o = decode({unit}, mode, OOA_BASE_AUDIO);
        check(o, {OOA_CORRUPT, OOA_STAGE_BASE, value(ooa::Eac3DecodeStatus::invalid_access_unit),
                  origin + converted.size(), 0});
        check_backend(o.diagnostic, ooa::Eac3DecodeStatus::invalid_access_unit,
                      value(ooa::Eac3Error::invalid_substream_order));
    }
}

// The room unit has one programme, so programme 2 (source ID 1) is absent.
// python_wrapper_tests checks the status and stage of an absent programme
// through the C ABI; this adds the base decoder's reason.
void absent_programme(const Bytes& room) {
    const auto o = decode({room}, OOA_ACCESS_UNIT, OOA_BASE_AUDIO, 1);
    check(o, {OOA_UNSUPPORTED, OOA_STAGE_BASE, value(ooa::Eac3DecodeStatus::unsupported_substream), origin, 0});
    check_backend(o.diagnostic, ooa::Eac3DecodeStatus::unsupported_substream,
                  value(ooa::Eac3SubstreamIssue::presentation_not_found));
}

// A unit of fewer than six audio blocks, or one cut inside a syncframe. In
// access-unit input the host's unit is final: the base decoder rejects it as
// CORRUPT. In byte-stream input the same bytes end the stream: the framer
// reports TRUNCATED once decoder_finish says no more bytes follow.
void incomplete_unit(const Bytes& room) {
    using ooa::Eac3Error;
    struct Case {
        Bytes bytes;
        Eac3Error error;
        uint64_t unit_offset;   // Where the base decoder's unit check fails.
        uint64_t stream_offset; // Where the byte-stream framer reports.
    };
    // The generator's three-block mono syncframe: half of a 1536-sample unit
    // (c_api_metadata_tests pairs two of them into one).
    const auto half = eac3_fixture::mono_frame(3, false, false).bytes;
    const Case cases[]{
        {{room.begin(), room.begin() + 5}, Eac3Error::truncated_header, 0, 0},
        {{room.begin(), room.end() - 1}, Eac3Error::truncated_frame, 0, 0},
        {half, Eac3Error::invalid_block_count, half.size(), half.size()},
    };
    for (const auto& c : cases) {
        auto o = decode({c.bytes}, OOA_ACCESS_UNIT, OOA_BASE_AUDIO);
        check(o, {OOA_CORRUPT, OOA_STAGE_BASE, value(ooa::Eac3DecodeStatus::invalid_access_unit),
                  origin + c.unit_offset, 0});
        check_backend(o.diagnostic, ooa::Eac3DecodeStatus::invalid_access_unit, value(c.error));
        CHECK(o.configs == 0);

        o = decode({c.bytes}, OOA_BYTE_STREAM, OOA_BASE_AUDIO);
        check(o, {OOA_TRUNCATED, OOA_STAGE_FRAMING, value(c.error), origin + c.stream_offset, 0});
        CHECK(!o.diagnostic.backend_known && o.configs == 0);
    }

    // The failed session takes the complete unit after decoder_reset.
    ooa_decoder_config config{sizeof(config)};
    config.intent = OOA_BASE_AUDIO;
    ooa_decoder* decoder{};
    CHECK(api.decoder_create(&config, &decoder) == OOA_OK);
    ooa_input input{sizeof(input)};
    input.bytes = room.data();
    input.byte_count = room.size() - 1;
    uint64_t used{};
    CHECK(api.decoder_push(decoder, &input, &used) == OOA_OK && used == room.size() - 1);
    ooa_frame* frame{};
    CHECK(api.decoder_receive(decoder, &frame) == OOA_CORRUPT && !frame);
    CHECK(api.decoder_push(decoder, &input, &used) == OOA_INVALID_STATE && !used);
    CHECK(api.decoder_reset(decoder, 1) == OOA_OK);
    input.byte_count = room.size();
    input.epoch = 1;
    CHECK(api.decoder_push(decoder, &input, &used) == OOA_OK && used == room.size());
    CHECK(api.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED);
    ooa_stream_config pending{sizeof(pending)};
    CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK);
    CHECK(api.decoder_accept_config(decoder, pending.config_id, 1) == OOA_OK);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_OK && frame);
    ooa_frame_info info{sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.sample_count == 1536 && info.epoch == 1);
    api.frame_release(frame);
    api.decoder_destroy(decoder);
}

// Where the JOC and OAMD payloads of the room unit start, in bits from the
// start of the syncframe (the inspect intent reports both).
struct Payloads {
    uint64_t joc, oamd;
};
Payloads locate(const Bytes& room) {
    ooa_decoder_config config{sizeof(config)};
    config.intent = OOA_INSPECT;
    ooa_decoder* decoder{};
    CHECK(api.decoder_create(&config, &decoder) == OOA_OK);
    ooa_input input{sizeof(input)};
    input.bytes = room.data();
    input.byte_count = room.size();
    uint64_t used{};
    CHECK(api.decoder_push(decoder, &input, &used) == OOA_OK);
    ooa_frame* frame{};
    CHECK(api.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED);
    ooa_stream_config pending{sizeof(pending)};
    CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK);
    CHECK(api.decoder_accept_config(decoder, pending.config_id, 0) == OOA_OK);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_OK);
    ooa_frame_info info{sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.joc_decoded && info.oamd_decoded);
    const auto& joc = info.inspect_joc_source;
    const auto& oamd = info.inspect_oamd_source;
    CHECK(joc.known && oamd.known && !joc.word_swapped && !oamd.word_swapped && oamd.bit_count == 128);
    ooa_blob_view blob{sizeof(blob)};
    CHECK(api.frame_blob(frame, oamd.blob_index, &blob) == OOA_OK && blob.source_byte_offset == 0);
    const Payloads p{joc.source_bit_offset, oamd.source_bit_offset};
    api.frame_release(frame);
    api.decoder_destroy(decoder);
    return p;
}

// The room's OAMD payload (TS 103 420; bit offsets from its start):
//    0  oa_md_version_bits = 0 (2), object_count_bits = 1 (5): two objects,
//    7  b_dyn_object_only_program = 0, 8 content_description = 0001 (beds),
//   12  b_bed_object_chan_distribute = 0, b_multiple_bed_instances_present = 0,
//       b_lfe_only = 0, b_standard_chan_assign = 1,
//   16  std_bed_channel_assignment_mask = 1 << 7 (10): the top-back pair,
//   26  b_alternate_object_data_present = 0, 27 element count = 2 (4),
//   31  object element: id 1 (4), size 4 bytes (5), 32 bits of element data,
//   72  trim element: id 2 (4), size 5 bytes (5), 40 bits: b_discard_unknown
//       at 81, then warp_mode (2) at 82, reserved (2), trim mode (2), ...
//  121  zero padding to 128.
constexpr uint64_t object_element = 31, object_element_bits = 4 + 5 + 32;
constexpr uint64_t trim_id = 72, warp_mode = 82;

void check_room_oamd(const Bytes& room, uint64_t o) {
    CHECK(get_bits(room, o, 7) == 1 && get_bits(room, o + 7, 9) == 0b0'0001'0001);
    CHECK(get_bits(room, o + 16, 10) == 1u << 7 && get_bits(room, o + 26, 5) == 2);
    CHECK(get_bits(room, o + object_element, 9) == (1u << 5 | 3u << 1) &&
          get_bits(room, o + trim_id, 9) == (2u << 5 | 4u << 1));
    CHECK(get_bits(room, o + warp_mode, 6) == 0b00'00'10 && get_bits(room, o + 121, 7) == 0);
}

// A new 128-bit OAMD payload for the same two bed slots, followed by the
// room's object element unchanged and no trim element. reserved_category
// sets the reserved content_description flag (array index 0) with one byte
// of reserved data; nonstandard assigns the same top-back pair through the
// 17-bit nonstandard mask (bits 12 and 13), whose slot order the library has
// not verified.
enum class Programme { plain, reserved_category, nonstandard };
void rewrite_oamd(Bytes& unit, const Bytes& room, uint64_t o, Programme kind) {
    Bytes payload(16);
    uint64_t at = 0;
    const auto put = [&](int width, unsigned v) {
        put_bits(payload, at, width, v);
        at += width;
    };
    put(8, get_bits(room, o, 8));
    put(4, kind == Programme::reserved_category ? 0b1001 : 0b0001);
    put(3, 0);
    if (kind == Programme::nonstandard) {
        put(1, 0);
        put(17, 1u << 12 | 1u << 13);
    } else {
        put(1, 1);
        put(10, 1u << 7);
    }
    if (kind == Programme::reserved_category) {
        put(4, 0); // One byte of reserved data.
        put(8, 0);
    }
    put(1, 0);
    put(4, 1);
    for (uint64_t i = 0; i < object_element_bits; ++i)
        put(1, get_bits(room, o + object_element + i, 1));
    CHECK(at <= 128);
    for (uint64_t i = 0; i < 128; ++i)
        put_bits(unit, o + i, 1, get_bits(payload, i, 1));
}

// TS 103 420: sequence_count (10 bits) follows joc_dmx_config_idx (3),
// joc_num_objects_bits (6), joc_ext_config_idx (3) and the clip gain (3 + 5).
// A unit continues the previous one when its count is the previous count
// % 1023 + 1. The JOC parser restarts the sequence at a count of 0, which
// therefore never continues one; counts wrap from 1023 to 1.
Bytes with_sequence(Bytes unit, uint64_t joc, unsigned count) {
    put_bits(unit, joc + 20, 10, count);
    return unit;
}
Bytes sealed(Bytes unit) {
    eac3_fixture::update_crc(unit);
    return unit;
}

void oamd_issues(const Bytes& room) {
    const auto payloads = locate(room);
    const uint64_t joc = payloads.joc, o = payloads.oamd;
    check_room_oamd(room, o);
    // The room's JOC header: downmix configuration 0 (its 5.0 base), two
    // objects, no extension; its sequence_count is 0, a restart. The rewritten
    // units below carry their own counts.
    CHECK(get_bits(room, joc, 12) == (0u << 9 | 1u << 3 | 0u) && get_bits(room, joc + 20, 10) == 0);
    constexpr unsigned first = 1, second = 2;
    control(room, OOA_COMPLETE_SCENE);
    const auto edited = [&](uint64_t at, int width, unsigned v) {
        auto unit = room;
        put_bits(unit, o + at, width, v);
        return sealed(unit);
    };
    const auto oamd_bit = [&](const Outcome& out, uint64_t at) {
        const auto& d = out.diagnostic;
        CHECK(d.bit_known && d.source_bit_offset == o + at && !d.backend_known);
    };

    // An OAMD problem the binding does not resolve: warp_mode 2 is reserved.
    // The trim element keeps its size; nothing else reads it first.
    auto out = decode({edited(warp_mode, 2, 2)}, OOA_ACCESS_UNIT, OOA_COMPLETE_SCENE);
    check(out, {OOA_BINDING_UNRESOLVED, OOA_STAGE_OAMD, OOA_ISSUE_RESERVED_WARP, origin, 0});
    oamd_bit(out, warp_mode);

    // Element id 3 is not assigned: the trim element's content becomes
    // unknown. The bit is the start of that element's data.
    out = decode({edited(trim_id, 4, 3)}, OOA_ACCESS_UNIT, OOA_COMPLETE_SCENE);
    check(out, {OOA_UNSUPPORTED, OOA_STAGE_OAMD, OOA_ISSUE_UNKNOWN_ELEMENT, origin, 0});
    oamd_bit(out, warp_mode);

    // oa_md_version_bits 1: only version 0 is defined.
    out = decode({edited(0, 2, 1)}, OOA_ACCESS_UNIT, OOA_COMPLETE_SCENE);
    check(out, {OOA_UNSUPPORTED, OOA_STAGE_OAMD, value(ooa::OamdError::unsupported_version), origin, 0});
    oamd_bit(out, 0);

    // Reserved programme category and nonstandard bed order. The rewritten
    // plain programme binds, alone and as the second unit of a sequence.
    const auto rewritten = [&](Programme kind, unsigned count) {
        auto unit = with_sequence(room, joc, count);
        rewrite_oamd(unit, room, o, kind);
        return sealed(unit);
    };
    const auto plain = rewritten(Programme::plain, first);
    control(plain, OOA_COMPLETE_SCENE);
    out = decode({plain, rewritten(Programme::plain, second)}, OOA_ACCESS_UNIT, OOA_COMPLETE_SCENE);
    CHECK(out.status == OOA_END && out.configs == 1 && out.frames >= 2);
    const struct {
        Programme kind;
        uint32_t issue;
        uint64_t bit;
    } programmes[]{{Programme::reserved_category, OOA_ISSUE_RESERVED_PROGRAM_CATEGORY, 8},
                   {Programme::nonstandard, OOA_ISSUE_UNVERIFIED_NONSTANDARD_ORDER, 16}};
    for (const auto& p : programmes) {
        // The first unit of a configuration: the topology check of the new
        // configuration refuses the programme before anything is bound.
        out = decode({rewritten(p.kind, first)}, OOA_ACCESS_UNIT, OOA_COMPLETE_SCENE);
        check(out, {OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, value(ooa::JocBindingStatus::unresolved_program),
                    origin, 0});
        oamd_bit(out, 0);
        // The same payload continuing a configuration with the same slots: no
        // topology check runs, and the OAMD issue itself is reported.
        out = decode({plain, rewritten(p.kind, second)}, OOA_ACCESS_UNIT, OOA_COMPLETE_SCENE);
        check(out, {OOA_BINDING_UNRESOLVED, OOA_STAGE_OAMD, int32_t(p.issue), origin + room.size(), 1});
        oamd_bit(out, p.bit);
        CHECK(out.configs == 1);
    }
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 3 && ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    const std::string_view mode = argv[1];
    const auto room = read_file(argv[2]);
    if (mode == "base") {
        if (!supports(OOA_CAP_DECODE))
            return 77;
        control(room, OOA_BASE_AUDIO);
        converted_from_ac3(room);
        absent_programme(room);
        incomplete_unit(room);
        return 0;
    }
    CHECK(mode == "oamd");
    if (!supports(OOA_CAP_DECODE) || !supports(OOA_CAP_JOC))
        return 77;
    oamd_issues(room);
    return 0;
}

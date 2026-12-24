// SPDX-License-Identifier: Apache-2.0
// Native DTS presentations, prediction and worker snapshots.
#include <ooa/ooa.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

_Static_assert(OOA_ABI_MINOR >= 17 && OOA_DTS_NATIVE_CORE == 64u && OOA_DTS_NATIVE_CORE_V1 == 5 &&
               OOA_DTS_NATIVE_XLL_CORE_V1 == 6 && OOA_DTS_NATIVE_HD_OBJECTS_V1 == 7 &&
               OOA_DTS_NATIVE_FIXED_HEIGHTS_V1 == 8, "ABI 1.17 DTS values");
_Static_assert(OOA_ABI_MINOR >= 18 && OOA_DTS_NATIVE_VQ == 128u, "ABI 1.18 DTS query");
#if OOA_ABI_MINOR >= 19
_Static_assert(OOA_DTS_NATIVE_X96 == 256u && OOA_DTS_NATIVE_96_24_V1 == 9, "ABI 1.19 DTS 96/24");
_Static_assert(OOA_DTS_NATIVE_XCH == 512u && OOA_DTS_NATIVE_ES_V1 == 10, "ABI 1.19 DTS-ES");
#endif
#if OOA_ABI_MINOR >= 20
_Static_assert(OOA_DTS_NATIVE_HRA == 1024u && OOA_DTS_NATIVE_HRA_V1 == 11, "ABI 1.20 DTS-HD HRA");
#endif
#if OOA_ABI_MINOR >= 21
_Static_assert(OOA_DTS_NATIVE_EXPRESS == 2048u && OOA_DTS_NATIVE_EXPRESS_V1 == 12, "ABI 1.21 DTS Express");
#endif
#if OOA_ABI_MINOR >= 96
_Static_assert(OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE == 0x00100000u, "ABI 1.96 XLL Core reference");
#endif

enum { samples = 512, q23 = 8388608 };
static const uint64_t epoch = UINT64_C(0x100000013), origin = UINT64_C(0x200000025);
static ooa_api_v1 api;
static uint8_t data[192 * 1024];
static uint32_t size;

static void load(const char* dir, const char* name) {
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s", dir, name);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    FILE* file = fopen(path, "rb");
    CHECK(file);
    size = (uint32_t)fread(data, 1, sizeof(data), file);
    CHECK(size && feof(file) && !ferror(file) && fclose(file) == 0);
}

static uint32_t capability(uint32_t feature, uint32_t flags, ooa_status expected) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature, .required_flags = flags};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &info) == expected);
    return info.supported;
}

static void reject_config(uint32_t presentation, uint32_t flags, uint32_t count, ooa_status expected) {
    const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = presentation,
                                .required_flags = flags, .object_count = count};
    ooa_dts_reader* reader = (void*)&api;
    CHECK(api.dts_create(&cfg, &reader) == expected && !reader);
}

static ooa_dts_reader* create(uint32_t presentation, uint32_t mode) {
    const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = mode, .presentation = presentation,
                                .required_flags = presentation == OOA_DTS_HD_OBJECTS_V1 ? OOA_DTS_HD_EXPANDED_SOURCES : 0,
                                .epoch = epoch, .start_sample = -samples, .source_byte_offset = origin};
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
    return reader;
}

static ooa_frame* packet(ooa_dts_reader* reader, uint32_t offset, uint32_t bytes) {
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, data + offset, bytes, &used, &frame) == OOA_OK && used == bytes && frame);
    return frame;
}

static ooa_frame* next(ooa_dts_reader* stream, uint32_t* offset, uint32_t chunk) {
    ooa_frame* frame = NULL;
    while (*offset < size) {
        const uint32_t n = size - *offset < chunk ? size - *offset : chunk;
        uint32_t used;
        const ooa_status status = api.dts_push(stream, data + *offset, n, &used, &frame);
        CHECK(used && used <= n);
        *offset += used;
        if (status == OOA_OK && frame) return frame;
        CHECK(status == OOA_NEED_INPUT && !frame && used == n);
    }
    CHECK(api.dts_finish(stream, &frame) == OOA_OK && frame);
    return frame;
}

static ooa_signal_view plane(const ooa_frame* frame, unsigned ch, unsigned frames) {
    ooa_signal_view signal = INIT(ooa_signal_view);
    CHECK(api.frame_signal(frame, ch, &signal) == OOA_OK && signal.samples);
    CHECK(signal.sample_count == frames && signal.sample_stride == 1);
    return signal;
}

static ooa_signal_view signal_at(const ooa_frame* frame, unsigned ch) {
    return plane(frame, ch, samples);
}

static ooa_dts_info verify_rate(const ooa_frame* frame, uint64_t generation, uint32_t index, uint32_t offset,
                                uint32_t profile, unsigned channels, unsigned points, unsigned factor) {
    const uint32_t mono[] = {OOA_CENTRE};
    const uint32_t surround[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                 OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_BACK_CENTRE};
    const uint32_t wide[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE, OOA_SIDE_LEFT, OOA_SIDE_RIGHT,
                             OOA_REAR_LEFT, OOA_REAR_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
                             OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT};
    const uint32_t* roles = channels == 1 ? mono : (channels == 6 || channels == 7) ? surround : wide;
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK);
    CHECK(info.sample_rate == 48000 * factor);
    CHECK(info.sample_count == (profile == OOA_DTS_EXPRESS ? 4096u : samples * factor));
    CHECK(info.epoch == generation && info.start_sample == (int64_t)index * info.sample_count - samples);
    CHECK(info.source_known && info.source_byte_offset == origin + offset && info.access_unit == index && info.sequence == index);
    CHECK(info.base_decoded && info.scene_bound && info.profile == OOA_SCENE_PROFILE);
    CHECK(info.intent == (points ? OOA_COMPLETE_SCENE : OOA_BASE_AUDIO));
    CHECK(info.signal_count == channels + points && info.element_count == 1 + points && info.update_count == points);
    ooa_dts_info details = INIT(ooa_dts_info);
    CHECK(api.dts_frame_info(frame, &details) == OOA_OK);
    CHECK(details.written_size == (details.required_size < sizeof(details) ? details.required_size : sizeof(details)));
    CHECK(details.written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(details.hd_au_flags));
    CHECK(details.access_unit_bytes && details.access_unit_bytes <= size - offset && !details.compatibility_fallback);
    CHECK(details.profile == profile);
    CHECK(details.standard_heights == (channels == 12));
    if (!points) CHECK(details.hd_fold == OOA_DTS_FOLD_NONE && !details.hd_declarations &&
                       !details.hd_position_mask && !details.hd_au_flags);
    for (unsigned i = 0; i < 8; ++i) {
        const unsigned mask = i ? 0 : (1u << points) - 1;
        CHECK(details.active_ids[i] == mask && details.available_ids[i] == mask);
    }
    ooa_element_view bed = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &bed) == OOA_OK && bed.kind == OOA_DIRECT_SPEAKERS && bed.element_id == 1);
    CHECK(bed.signal_count == channels && bed.signal_ids && bed.speakers.count == channels && bed.speakers.data);
    CHECK(bed.speakers.stride >= sizeof(ooa_speaker));
    for (unsigned c = 0; c < channels; ++c) {
        const ooa_speaker* speaker = (const void*)((const uint8_t*)bed.speakers.data + c * bed.speakers.stride);
        CHECK(speaker->role == roles[c] && bed.signal_ids[c] == plane(frame, c, info.sample_count).signal_id);
    }
    return details;
}

static ooa_dts_info verify(const ooa_frame* frame, uint64_t generation, uint32_t index, uint32_t offset,
                           uint32_t profile, unsigned channels, unsigned points) {
    return verify_rate(frame, generation, index, offset, profile, channels, points, profile == OOA_DTS_96_24 ? 2 : 1);
}

static void compare_pcm(const ooa_frame* a, const ooa_frame* b, unsigned planes, unsigned frames) {
    for (unsigned i = 0; i < planes; ++i) {
        const ooa_signal_view x = plane(a, i, frames), y = plane(b, i, frames);
        CHECK(x.signal_id == y.signal_id && !memcmp(x.samples, y.samples, frames * sizeof(float)));
    }
}

static void same_pcm(const ooa_frame* a, const ooa_frame* b, unsigned planes) {
    compare_pcm(a, b, planes, samples);
}

static ooa_dts_reader* snapshot(ooa_dts_reader* reader, uint64_t generation) {
    ooa_dts_reader* copy = NULL;
    CHECK(api.dts_clone(reader, generation, &copy) == OOA_OK && copy && copy != reader);
    return copy;
}

static void objects(const ooa_frame* frame, uint32_t au, unsigned channels, unsigned count);

// Fork after the first AU with half of the next AU already accepted.
// D4 AU 1 inherits the ExSS map. AU 2 then consumes Core residuals.
static void split_stream(uint32_t presentation, unsigned channels, unsigned points) {
    uint32_t profile = presentation == OOA_DTS_NATIVE_CORE_V1 ? OOA_DTS_CORE : OOA_DTS_HD_MA;
    if (presentation == OOA_DTS_AUTO || presentation == OOA_DTS_COMPATIBILITY_BED)
        profile = OOA_DTS_HD_MA_X; // Fixed-height fixture, before or after unfolding.
#if OOA_ABI_MINOR >= 21
    if (presentation == OOA_DTS_NATIVE_EXPRESS_V1) profile = OOA_DTS_EXPRESS;
#endif
    const unsigned frames = profile == OOA_DTS_EXPRESS ? 4096u : samples;
    ooa_dts_reader* source = create(presentation, OOA_BYTE_STREAM);
    uint32_t consumed = 0, used;
    ooa_frame* first = next(source, &consumed, size);
    uint32_t offset = verify(first, epoch, 0, 0, profile, channels, points).access_unit_bytes;
    const ooa_signal_view held = plane(first, 0, frames);
    float saved[4096];
    memcpy(saved, held.samples, frames * sizeof(float));
    const uint32_t split = offset + offset / 2;
    CHECK(consumed < split && split < size);
    ooa_frame* out = first;
    CHECK(api.dts_push(source, data + consumed, split - consumed, &used, &out) == OOA_NEED_INPUT);
    CHECK(!out && used == split - consumed);
    uint32_t resumed = split;
    consumed = split;
    ooa_dts_reader* copy = snapshot(source, epoch + 1);
    CHECK(api.dts_preroll(copy, data, offset) == OOA_INVALID_STATE);

    // EOF on a separate branch must leave both live readers untouched.
    ooa_dts_reader* cut = snapshot(copy, epoch + 2);
    CHECK(api.dts_finish(cut, &out) == OOA_TRUNCATED && !out);
    ooa_diagnostic d = INIT(ooa_diagnostic);
    CHECK(api.dts_diagnostic(cut, &d) == OOA_OK && d.stage == OOA_STAGE_FRAMING && d.epoch == epoch + 2);
    CHECK(d.au_known && d.access_unit == 1 && d.sample_known && d.sample == (int64_t)frames - samples);
    ooa_dts_reader* invalid = cut;
    CHECK(api.dts_clone(cut, epoch + 3, &invalid) == OOA_INVALID_STATE && !invalid);
    api.dts_destroy(cut);

    for (unsigned i = 1; i <= 2; ++i) {
        ooa_frame* reference = next(source, &consumed, size);
        if (i == 2) {
            CHECK(api.dts_reset(source, epoch + 3, 700, 900) == OOA_OK);
            api.dts_destroy(source);
        }
        out = next(copy, &resumed, 31);
        const ooa_dts_info a = verify(reference, epoch, i, offset, profile, channels, points);
        const ooa_dts_info b = verify(out, epoch + 1, i, offset, profile, channels, points);
        CHECK(a.access_unit_bytes == b.access_unit_bytes && a.hd_au_flags == b.hd_au_flags);
        CHECK(a.hd_fold == b.hd_fold && a.hd_position_mask == b.hd_position_mask);
        compare_pcm(reference, out, channels + points, frames);
        if (points) objects(out, i, channels, points);
        offset += a.access_unit_bytes;
        api.frame_release(reference);
        api.frame_release(out);
    }
    api.dts_destroy(copy);
    verify(first, epoch, 0, 0, profile, channels, points);
    CHECK(!memcmp(saved, held.samples, frames * sizeof(float)));
    api.frame_release(first);
}

static void fixed_heights(const char* dir, uint32_t compatibility) {
    load(dir, "fixed.dts");
    if (api.abi_minor >= 18) split_stream(OOA_DTS_NATIVE_FIXED_HEIGHTS_V1, 12, 0);
    ooa_dts_reader* reader = create(OOA_DTS_NATIVE_FIXED_HEIGHTS_V1, OOA_ACCESS_UNIT);
    ooa_frame* first = packet(reader, 0, size / 3);
    verify(first, epoch, 0, 0, OOA_DTS_HD_MA, 12, 0);
    if (compatibility) {
        split_stream(OOA_DTS_AUTO, 12, 0);
        split_stream(OOA_DTS_COMPATIBILITY_BED, 8, 0);
        ooa_dts_reader* legacy = create(OOA_DTS_AUTO, OOA_ACCESS_UNIT);
        ooa_frame* reference = packet(legacy, 0, size / 3);
        same_pcm(first, reference, 12);
        api.frame_release(reference);
        api.dts_destroy(legacy);
    }
    load(dir, "bed-only.dts");
    ooa_frame* out = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, data, size, &used, &out) == OOA_UNSUPPORTED && !out);
    CHECK(api.dts_reset(reader, epoch, -samples, origin) == OOA_OK);
    CHECK(api.dts_push(reader, data, size, &used, &out) == OOA_UNSUPPORTED && !out);
    api.dts_destroy(reader);
    // The fixture's height ramps contribute at -3 dB to FL, FR, Lsr and Rsr.
    const int start[] = {-5677, -5296, 1301, 5204, 6505, 7806, -1012, -631, 11709, 13010, 14311, 15612};
    for (unsigned i = 0; i < 12; ++i) CHECK(signal_at(first, i).samples[0] * q23 == start[i]);
    api.frame_release(first);
}

static void core(const char* dir, int predicted) {
    load(dir, predicted ? "adpcm.dts" : "core-varying.dts");
    if (api.abi_minor >= 18) split_stream(OOA_DTS_NATIVE_CORE_V1, 2, 0);
    // FFmpeg 9.1 -flags +bitexact, signed Q23 at the start, second
    // subframe and end of each AU. The predicted stream uses a low-band
    // predictor and a high-band VQ row on both channels, with HFLAG 0/1/1.
    const unsigned positions[] = {0, 256, 511};
    const int varying[3][3][2] = {
        {{-5, -10}, {308272, 616544}, {828941, 1657884}},
        {{751307, 1502613}, {520107, 1040215}, {207230, 414459}},
        {{187830, 375661}, {284161, 568322}, {466278, 932557}},
    };
    const int adpcm[3][3][2] = {
        {{0, 0}, {-10709, 10666}, {24482, -481}},
        {{21598, 97}, {17342, 22104}, {3804, 7162}},
        {{998, 12629}, {23041, -45797}, {8711, -51120}},
    };
    const int (*reference)[3][2] = predicted ? adpcm : varying;
    const uint32_t bytes = size / 3;
    ooa_dts_reader* stream = create(OOA_DTS_NATIVE_CORE_V1, OOA_BYTE_STREAM);
    ooa_dts_reader* reader = create(OOA_DTS_NATIVE_CORE_V1, OOA_ACCESS_UNIT);
    ooa_frame* held[3];
    uint32_t offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        held[i] = next(stream, &offset, 1);
        CHECK(verify(held[i], epoch, i, i * bytes, OOA_DTS_CORE, 2, 0).access_unit_bytes == bytes);
        for (unsigned ch = 0; ch < 2; ++ch) {
            const float* pcm = signal_at(held[i], ch).samples;
            for (unsigned j = 0; j < 3; ++j) CHECK(pcm[positions[j]] * q23 == reference[i][j][ch]);
        }
    }
    ooa_frame* out = held[0];
    CHECK(offset == size && api.dts_finish(stream, &out) == OOA_END && !out);
    if (api.abi_minor >= 18) {
        ooa_dts_reader* invalid = stream;
        CHECK(api.dts_clone(stream, epoch + 1, &invalid) == OOA_INVALID_STATE && !invalid);
    }
    api.dts_destroy(stream);

    // Starting directly at the second AU must differ from a warmed bank.
    out = packet(reader, bytes, bytes);
    CHECK(signal_at(out, 0).samples[0] != signal_at(held[1], 0).samples[0]);
    api.frame_release(out);
    CHECK(api.dts_preroll(reader, data, bytes) == OOA_INVALID_STATE);
    CHECK(api.dts_reset(reader, epoch + 1, 37, origin + bytes) == OOA_OK);
    CHECK(api.dts_preroll(reader, data, bytes) == OOA_OK);
    for (unsigned i = 1; i < 3; ++i) {
        out = packet(reader, i * bytes, bytes);
        ooa_frame_info info = INIT(ooa_frame_info);
        CHECK(api.frame_info(out, &info) == OOA_OK && info.epoch == epoch + 1 && info.access_unit == i - 1);
        CHECK(info.start_sample == 37 + (i - 1) * samples && info.source_byte_offset == origin + i * bytes);
        same_pcm(held[i], out, 2);
        api.frame_release(out);
    }
    CHECK(api.dts_reset(reader, epoch, -samples, origin) == OOA_OK);
    out = packet(reader, 0, bytes);
    same_pcm(held[0], out, 2);
    api.frame_release(out);
    if (predicted) {
        // Clear only HFLAG on AU 1. The synthesis bank stays warm but
        // the predictor loses its preceding four reconstructed samples.
        data[bytes + 10] &= 0xfe;
        out = packet(reader, bytes, bytes);
        CHECK(signal_at(out, 0).samples[256] * q23 == -7855);
        CHECK(signal_at(out, 1).samples[256] * q23 == 70804);
        api.frame_release(out);
    }
    api.dts_destroy(reader);
    for (unsigned i = 0; i < 3; ++i) api.frame_release(held[i]);
}

static void objects(const ooa_frame* frame, uint32_t au, unsigned channels, unsigned count) {
    // dts_mode1.hpp assigns a distinct sequence to each point and, on
    // 7.1.4, four height planes. The D1 waveforms have 20-bit precision.
    const unsigned heights = channels == 12 ? 4 : 0;
    for (unsigned i = 0; i < count + heights; ++i) {
        const ooa_signal_view plane = signal_at(frame, i < count ? channels + i : 8 + i - count);
        for (unsigned n = 0; n < samples; ++n) {
            const int v = (int)((i + 1) * 701 + n + 187 * (au % 2));
            CHECK(plane.samples[n] * (count == 2 ? 524288 : q23) == ((n >> i) & 1 ? -v : v));
        }
        if (i >= count) continue;
        ooa_element_view point = INIT(ooa_element_view);
        CHECK(api.frame_element(frame, 1 + i, &point) == OOA_OK && point.kind == OOA_OBJECT);
        CHECK(point.signal_count == 1 && point.signal_ids && point.signal_ids[0] == plane.signal_id);
        CHECK(point.element_id == 0x100u + i && plane.signal_id == point.element_id);
        ooa_update_view update = INIT(ooa_update_view);
        CHECK(api.frame_update(frame, i, &update) == OOA_OK && update.element_id == point.element_id);
        CHECK(update.kind == OOA_PHYSICAL_LINEAR && update.activation == OOA_INITIAL && update.absolute_time_known);
        CHECK(update.begin_sample == ((int64_t)au - 1) * samples && update.end_sample == update.begin_sample);
        CHECK(update.first.gain == 1 && update.last.gain == 1);
        if (count == 2 || (count == 5 && (i == 1 || i == 4))) {
            const ooa_vec3 p = update.first.position;
            CHECK(i + 1 == count ? p.x > 0 : p.x < 0);
            CHECK(au % 2 ? p.z == 0 : p.z > .2 && p.z < .21);
        }
    }
}

static void reject_packet(ooa_dts_reader* reader, uint32_t bytes, uint32_t stage) {
    ooa_frame* frame = (void*)&api;
    uint32_t used;
    CHECK(api.dts_push(reader, data, bytes, &used, &frame) == OOA_UNSUPPORTED && !frame && used == bytes);
    ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
    CHECK(api.dts_diagnostic(reader, &diagnostic) == OOA_OK && diagnostic.status == OOA_UNSUPPORTED);
    CHECK(diagnostic.stage == stage && diagnostic.epoch == epoch && diagnostic.au_known && !diagnostic.access_unit);
    CHECK(api.dts_push(reader, data, bytes, &used, &frame) == OOA_INVALID_STATE && !frame && !used);
    CHECK(api.dts_reset(reader, epoch, -samples, origin) == OOA_OK);
}

#if OOA_ABI_MINOR >= 41
static void dual_mono(const char* dir) {
    const uint32_t choices[] = {OOA_DTS_NATIVE_MONO_A_V1, OOA_DTS_NATIVE_MONO_B_V1};
    const uint32_t counts[] = {512, 351, 193}, padding[] = {0, 31, 1};
    ooa_dts_reader* stereo = create(OOA_DTS_NATIVE_CORE_V1, OOA_ACCESS_UNIT);
    load(dir, "core-varying.dts");
    const uint32_t bytes = size / 3;
    ooa_frame* ref[2];
    ref[0] = packet(stereo, 0, bytes);
    ref[1] = packet(stereo, bytes, bytes);
    CHECK(signal_at(ref[0], 0).samples[0] != signal_at(ref[0], 1).samples[0]);
    for (unsigned ch = 0; ch < 2; ++ch) {
        ooa_dts_reader* r = create(choices[ch], OOA_BYTE_STREAM);
        load(dir, "core-dual.dts");
        uint32_t offset = 0;
        int64_t start = -samples;
        for (unsigned i = 0; i < 3; ++i) {
            ooa_frame* frame = next(r, &offset, 1);
            ooa_frame_info info = INIT(ooa_frame_info);
            CHECK(api.frame_info(frame, &info) == OOA_OK && info.start_sample == start &&
                  info.sample_count == counts[i] && info.source_byte_offset == origin + i * bytes);
            ooa_dts_info d = {.struct_size = offsetof(ooa_dts_info, core_padding_samples),
                              .core_padding_samples = UINT32_MAX};
            CHECK(api.dts_frame_info(frame, &d) == OOA_OK && d.core_padding_samples == UINT32_MAX);
            d.struct_size = sizeof(d);
            CHECK(api.dts_frame_info(frame, &d) == OOA_OK && d.profile == OOA_DTS_CORE &&
                  d.core_padding_samples == padding[i] && d.access_unit_bytes == bytes);
            const float* expected = signal_at(ref[i != 0], ch).samples + (i == 2 ? 320 : 0);
            const ooa_signal_view mono = plane(frame, 0, counts[i]);
            CHECK(info.signal_count == 1 && mono.signal_id == OOA_CENTRE + 1);
            CHECK(!memcmp(mono.samples, expected, (counts[i] - padding[i]) * sizeof(float)));
            for (unsigned j = counts[i] - padding[i]; j < counts[i]; ++j) CHECK(mono.samples[j] == 0);
            start += counts[i];
            api.frame_release(frame);
        }
        api.dts_destroy(r);
        r = create(choices[ch], OOA_ACCESS_UNIT);
        load(dir, "core-varying.dts");
        reject_packet(r, bytes, OOA_STAGE_BASE);
        api.dts_destroy(r);
    }
    load(dir, "core-dual.dts");
    CHECK(api.dts_reset(stereo, epoch, 0, origin) == OOA_OK);
    reject_packet(stereo, bytes, OOA_STAGE_BASE);
    api.dts_destroy(stereo);
    api.frame_release(ref[0]);
    api.frame_release(ref[1]);
}
#endif

#if OOA_ABI_MINOR >= 19
static void core_extension(const char* dir, const char* fixture, uint32_t presentation,
                           uint32_t profile, unsigned channels, const int expected[3][3]) {
    const unsigned frames = profile == OOA_DTS_96_24 ? 2 * samples : samples;
    ooa_dts_reader* reader = create(presentation, OOA_ACCESS_UNIT);
    load(dir, "core-varying.dts");
    reject_packet(reader, size / 3, OOA_STAGE_BASE);
    load(dir, fixture);
    ooa_dts_reader* stream = create(presentation, OOA_BYTE_STREAM);
    uint32_t received = 0, offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        ooa_frame* reference = next(stream, &received, 37);
        const uint32_t bytes = verify(reference, epoch, i, offset, profile, channels, 0).access_unit_bytes;
        ooa_frame* frame = packet(reader, offset, bytes);
        CHECK(verify(frame, epoch + (i != 0), i, offset, profile, channels, 0).access_unit_bytes == bytes);
        for (unsigned c = 0; c < channels; ++c)
            CHECK(!memcmp(plane(reference, c, frames).samples, plane(frame, c, frames).samples, frames * sizeof(float)));
        const float* pcm = plane(frame, channels - 1, frames).samples;
        CHECK(pcm[0] * q23 == expected[i][0] && pcm[frames / 2] * q23 == expected[i][1]);
        CHECK(pcm[frames - 1] * q23 == expected[i][2]);
        offset += bytes;
        api.frame_release(reference);
        api.frame_release(frame);
        if (!i) {
            ooa_dts_reader* copy = snapshot(reader, epoch + 1);
            api.dts_destroy(reader);
            reader = copy;
        }
    }
    ooa_frame* end = NULL;
    CHECK(offset == size && received == size && api.dts_finish(stream, &end) == OOA_END && !end);
    api.dts_destroy(stream);
    api.dts_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 96
static void xll_double_rate(const char* dir, uint32_t supported) {
    // AU 0 is independent. Only AU 1 adds the 96 kHz Core reference to
    // its left low band before the two bands join at 192 kHz.
    enum { factor = 4, frames = factor * samples };
    load(dir, "ma-192000.dts");
    ooa_dts_reader* reader = create(OOA_DTS_NATIVE_XLL_CORE_V1, OOA_BYTE_STREAM);
    uint32_t received = 0;
    ooa_frame* first = next(reader, &received, size);
    uint32_t offset = verify_rate(first, epoch, 0, 0, OOA_DTS_HD_MA, 2, 0, factor).access_unit_bytes;
    ooa_frame* out = NULL;
    if (!supported) {
        uint32_t used;
        CHECK(api.dts_push(reader, data + received, size - received, &used, &out) == OOA_UNSUPPORTED && !out);
        ooa_diagnostic d = INIT(ooa_diagnostic);
        CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.stage == OOA_STAGE_BASE);
        CHECK(d.au_known && d.access_unit == 1 && d.sample_known && d.sample == frames - samples);
        CHECK(d.byte_known && d.source_byte_offset == origin + offset);
    } else {
        out = next(reader, &received, size);
        offset += verify_rate(out, epoch, 1, offset, OOA_DTS_HD_MA, 2, 0, factor).access_unit_bytes;
        // FFmpeg 9.1 +bitexact samples from dts_xll_residual_tests.cpp.
        const float* left = plane(out, 0, frames).samples;
        CHECK(left[0] * q23 == 8148 && left[frames / 2] * q23 == 990872 && left[frames - 1] * q23 == 999995);
        CHECK(!memcmp(plane(out, 1, frames).samples, plane(first, 1, frames).samples, frames * sizeof(float)));
        api.frame_release(out);
        out = next(reader, &received, size);
        offset += verify_rate(out, epoch, 2, offset, OOA_DTS_HD_MA, 2, 0, factor).access_unit_bytes;
        compare_pcm(first, out, 2, frames);
        api.frame_release(out);
        CHECK(received == size && offset == size && api.dts_finish(reader, &out) == OOA_END && !out);
    }
    api.frame_release(first);
    api.dts_destroy(reader);
}
#endif

struct hd_case {
    const char* file;
    unsigned channels, points, fold, position_mask, units;
};

static void hd(const char* dir, const struct hd_case* test, int compatibility) {
    ooa_dts_reader* stream = create(OOA_DTS_NATIVE_HD_OBJECTS_V1, OOA_BYTE_STREAM);
    ooa_dts_reader* seek = create(OOA_DTS_NATIVE_HD_OBJECTS_V1, OOA_ACCESS_UNIT);
    ooa_dts_reader* core_reader = create(OOA_DTS_NATIVE_CORE_V1, OOA_ACCESS_UNIT);
    ooa_dts_reader* xll = create(OOA_DTS_NATIVE_XLL_CORE_V1, OOA_ACCESS_UNIT);
    ooa_dts_reader* legacy = compatibility ? create(OOA_DTS_HD_OBJECTS_V1, OOA_ACCESS_UNIT) : NULL;
    const unsigned channels = test->channels, points = test->points;
    const unsigned coded51[] = {1, 2, 0, 5, 3, 4};
    const unsigned coded71[] = {1, 2, 0, 3, 4, 5, 6, 7};
    const unsigned* coded = channels == 6 ? coded51 : coded71;
    const unsigned bed_channels = channels == 6 ? 6 : 8;
    const int history = test->fold == OOA_DTS_FOLD_MIXED;
    if (history) {
        load(dir, "core-varying.dts");
        reject_packet(xll, size / 3, OOA_STAGE_BASE);
        load(dir, "fixed.dts");
        reject_packet(seek, size / 3, OOA_STAGE_RECONSTRUCTION);
    }
    load(dir, test->file);
    if (history && api.abi_minor >= 18) {
        split_stream(OOA_DTS_NATIVE_XLL_CORE_V1, bed_channels, 0);
        split_stream(OOA_DTS_NATIVE_HD_OBJECTS_V1, channels, points);
    }
    uint32_t offset = 0, received = 0;
    for (uint32_t au = 0; au < test->units; ++au) {
        ooa_frame* scene = next(stream, &received, 113);
        const ooa_dts_info details = verify(scene, epoch, au, offset, OOA_DTS_HD_MA, channels, points);
        const int residual = history && au == 2;
        const uint32_t flags = (history && au == 1 ? 0u : OOA_DTS_HD_STATIC_FIELDS) |
                               (residual ? OOA_DTS_HD_CORE_RESIDUAL : 0u);
        CHECK(details.hd_au_flags == flags && details.hd_position_mask == test->position_mask);
        CHECK(details.hd_fold == test->fold);
        CHECK(details.hd_declarations == (points == 3 ? 1u : points));
        objects(scene, au, channels, points);
        const uint32_t bytes = details.access_unit_bytes;
        ooa_frame* base = packet(core_reader, offset, bytes);
        ooa_frame* bed = packet(xll, offset, bytes);
        CHECK(verify(base, epoch, au, offset, OOA_DTS_CORE, 6, 0).access_unit_bytes == bytes);
        CHECK(verify(bed, epoch, au, offset, OOA_DTS_HD_MA, bed_channels, 0).access_unit_bytes == bytes);
        // The first bit of the first XLL set selects a centre residual
        // only in AU 2. Earlier independent sets must advance Core history.
        const float* centre = signal_at(base, 2).samples;
        // FFmpeg 9.1 -flags +bitexact on the three 192-byte Core frames.
        if (residual) CHECK(centre[0] * q23 == 751303);
        for (unsigned c = 0; c < bed_channels; ++c) {
            const float* pcm = signal_at(bed, c).samples;
            const float* unfolded = signal_at(scene, c).samples;
            for (unsigned n = 0; n < samples; ++n) {
                const int v = (int)((coded[c] + 1) * 1301 + n);
                const float contribution = residual && c == 2 ? centre[n] * q23 : 0;
                CHECK(pcm[n] * q23 == (n % 2 ? -v : v) + contribution);
                // D0 5.1 AU 1 folds its only point into L at unity.
                if (channels == 6 && au == 1) {
                    const int point = (int)(701 + 187 + n);
                    const int left = c == 0 ? (n % 2 ? -point : point) : 0;
                    CHECK(unfolded[n] * q23 == (n % 2 ? -v : v) - left);
                }
            }
        }
        if (history && au < 2) {
            CHECK(api.dts_preroll(seek, data + offset, bytes) == OOA_OK);
            if (!au && api.abi_minor >= 18) {
                // AU 1 still needs the original mapping and must be accepted
                // as preroll, with the new reader's timeline left at zero AUs.
                ooa_dts_reader* copy = snapshot(seek, epoch + 1);
                api.dts_destroy(seek);
                seek = copy;
            }
        } else {
            ooa_frame* replay = packet(seek, offset, bytes);
            if (residual && api.abi_minor >= 18)
                verify(replay, epoch + 1, 0, 0, OOA_DTS_HD_MA, channels, points);
            same_pcm(scene, replay, channels + points);
            api.frame_release(replay);
        }
        if (legacy) {
            ooa_frame* reference = packet(legacy, offset, bytes);
            same_pcm(scene, reference, channels + points);
            api.frame_release(reference);
        }
        api.frame_release(scene);
        api.frame_release(base);
        api.frame_release(bed);
        offset += bytes;
    }
    ooa_frame* end = NULL;
    CHECK(offset == size && received == size && api.dts_finish(stream, &end) == OOA_END && !end);
    api.dts_destroy(stream);
    api.dts_destroy(seek);
    api.dts_destroy(core_reader);
    api.dts_destroy(xll);
    api.dts_destroy(legacy);
}

int main(int argc, char** argv) {
#if OOA_ABI_MINOR >= 21
    const uint32_t express = argc >= 3 && !strcmp(argv[argc - 1], "--express");
    if (express) --argc;
#endif
    const uint32_t hra = argc == 3 && !strcmp(argv[2], "--hra");
    const uint32_t high_rate = hra || (argc == 3 && !strcmp(argv[2], "--x96"));
    CHECK(argc == 1 || argc == 2 || high_rate || (argc == 3 && !strcmp(argv[2], "--vq")));
    CHECK(ooa_get_api(1, 8, sizeof(api), &api) == OOA_OK);
    const uint32_t enabled = argc >= 2, vq = argc == 3;
#if OOA_ABI_MINOR >= 96
    const uint32_t double_rate = OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE;
    if (api.abi_minor < 96) {
        capability(OOA_CAP_DTS_DECODE, double_rate, OOA_UNSUPPORTED);
    } else {
        const uint32_t supported = capability(OOA_CAP_DTS_DECODE, double_rate, OOA_OK);
        capability(OOA_CAP_DTS_DECODE, double_rate | OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, double_rate | OOA_DTS_NATIVE_XLL, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_UHD_OBJECTS, double_rate, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_XLL_CORE_V1, double_rate, 0, OOA_UNSUPPORTED);
        if (enabled) xll_double_rate(argv[1], supported);
        else CHECK(!supported);
    }
#endif
#if OOA_ABI_MINOR >= 49
    if (api.abi_minor >= 49) {
        const uint32_t mode = OOA_DTS_NATIVE_EXSS_MIX_V1;
        const uint32_t flag = OOA_DTS_EXSS_MIX_RESAMPLE;
        const uint32_t select = OOA_DTS_SELECT_EXSS_PRESENTATION;
        reject_config(mode, flag, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_CORE_V1, select | flag, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_UHD_OBJECTS, flag, 0, OOA_UNSUPPORTED);
        if (enabled) {
            // Resampling alone reads no fields past the programme ID.
            ooa_dts_config cfg = {.struct_size = offsetof(ooa_dts_config, exss_mix_drc_percent),
                                  .required_flags = select | flag, .presentation = mode};
            ooa_dts_reader* reader = NULL;
            CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
            api.dts_destroy(reader);
            cfg.required_flags |= OOA_DTS_EXSS_MIX_DRC_PERCENT;
            CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
            cfg.struct_size = sizeof(cfg);
            cfg.exss_mix_drc_percent = 60;
            CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
            api.dts_destroy(reader);
        } else reject_config(mode, select | flag, 0, OOA_UNSUPPORTED);
    }
#endif
#if OOA_ABI_MINOR >= 44
    if (api.abi_minor >= 44) {
        const uint32_t flag = OOA_DTS_EXSS_MIX_DRC_PERCENT;
        const uint32_t mix = OOA_DTS_NATIVE_EXSS_MIX_V1;
        const uint32_t select = OOA_DTS_SELECT_EXSS_PRESENTATION;
        reject_config(mix, flag, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_CORE_V1, select | flag, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_UHD_OBJECTS, flag, 0, OOA_UNSUPPORTED);
        if (enabled) {
            ooa_dts_config cfg = {.struct_size = offsetof(ooa_dts_config, exss_mix_drc_percent) + 3,
                                  .required_flags = select | flag, .presentation = mix};
            ooa_dts_reader* reader = NULL;
            CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
            cfg.struct_size = sizeof(cfg);
            cfg.exss_mix_drc_percent = 101;
            CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
            cfg.required_flags = select; // Older callers can leave arbitrary tail padding.
            CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
            api.dts_destroy(reader);
        } else reject_config(mix, select | flag, 0, OOA_UNSUPPORTED);
    }
#endif
#if OOA_ABI_MINOR >= 43
    if (api.abi_minor >= 43) {
        const uint32_t mode = OOA_DTS_NATIVE_EXSS_MIX_V1;
        const uint32_t select = OOA_DTS_SELECT_EXSS_PRESENTATION;
        reject_config(mode, OOA_DTS_SELECT_EXPRESS_PRESENTATION, 0, OOA_UNSUPPORTED);
        if (enabled) {
            reject_config(mode, 0, 0, OOA_INVALID_ARGUMENT);
            reject_config(mode, select, 1, OOA_INVALID_ARGUMENT);
            const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = mode, .required_flags = select};
            ooa_dts_reader* reader = NULL;
            CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
            load(argv[1], "core-varying.dts");
            uint32_t used;
            ooa_frame* frame = NULL;
            CHECK(api.dts_push(reader, data, size / 3, &used, &frame) == OOA_UNSUPPORTED && !frame);
            CHECK(used == size / 3);
            api.dts_destroy(reader);
        } else reject_config(mode, select, 0, OOA_UNSUPPORTED);
    }
#endif
#if OOA_ABI_MINOR >= 42
    if (api.abi_minor >= 42) {
        const uint32_t select = OOA_DTS_SELECT_EXSS_PRESENTATION;
        const uint32_t available = capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XLL, OOA_OK);
        capability(OOA_CAP_DTS_DECODE, select, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, select | OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_AUTO, select, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_UHD_OBJECTS, select, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_ACE_V1, select, 0, OOA_UNSUPPORTED);
        if (available) {
            ooa_dts_config cfg = {.struct_size = offsetof(ooa_dts_config, exss_presentation) + 3,
                                  .required_flags = select, .presentation = OOA_DTS_NATIVE_XLL_V1};
            ooa_dts_reader* reader = NULL;
            CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
            cfg.struct_size = sizeof(cfg);
            cfg.exss_presentation = 8;
            CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
            cfg.required_flags = 0;
            CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
            api.dts_destroy(reader);
        }
    }
#endif
#if OOA_ABI_MINOR >= 21
    if (api.abi_minor < 21) {
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_EXPRESS, OOA_UNSUPPORTED);
        CHECK(!express);
    } else {
        const uint32_t flag = OOA_DTS_NATIVE_EXPRESS;
        CHECK(capability(OOA_CAP_DTS_DECODE, flag, OOA_OK) == express);
        capability(OOA_CAP_DTS_DECODE, flag | OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_EXPRESS_V1, flag, 0, OOA_UNSUPPORTED);
        if (express) {
            reject_config(OOA_DTS_NATIVE_EXPRESS_V1, 0, 1, OOA_INVALID_ARGUMENT);
            load(argv[1], "express.dts");
            split_stream(OOA_DTS_NATIVE_EXPRESS_V1, 6, 0);
        } else reject_config(OOA_DTS_NATIVE_EXPRESS_V1, 0, 0, OOA_UNSUPPORTED);
    }
#endif
#if OOA_ABI_MINOR >= 20
    if (api.abi_minor < 20) {
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_HRA, OOA_UNSUPPORTED);
        CHECK(!hra);
    } else {
        CHECK(capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_HRA, OOA_OK) == hra);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_HRA | OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_HRA_V1, OOA_DTS_NATIVE_HRA, 0, OOA_UNSUPPORTED);
        if (hra) reject_config(OOA_DTS_NATIVE_HRA_V1, 0, 1, OOA_INVALID_ARGUMENT);
        else reject_config(OOA_DTS_NATIVE_HRA_V1, 0, 0, OOA_UNSUPPORTED);
    }
#endif
#if OOA_ABI_MINOR >= 19
    if (api.abi_minor < 19) {
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_X96, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XCH, OOA_UNSUPPORTED);
        CHECK(!high_rate);
    } else {
        CHECK(capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_X96, OOA_OK) == high_rate);
        CHECK(capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XCH, OOA_OK) == enabled);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XCH | OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_XCH | OOA_DTS_NATIVE_X96, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_X96 | OOA_DTS_NATIVE_VQ, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_X96 | OOA_SCENE_CLONEABLE, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_FIXED_HEIGHTS, OOA_DTS_NATIVE_X96, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_96_24_V1, OOA_DTS_NATIVE_X96, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_ES_V1, OOA_DTS_NATIVE_XCH, 0, OOA_UNSUPPORTED);
        if (high_rate) reject_config(OOA_DTS_NATIVE_96_24_V1, 0, 1, OOA_INVALID_ARGUMENT);
        else reject_config(OOA_DTS_NATIVE_96_24_V1, 0, 0, OOA_UNSUPPORTED);
        if (enabled) reject_config(OOA_DTS_NATIVE_ES_V1, 0, 1, OOA_INVALID_ARGUMENT);
        else reject_config(OOA_DTS_NATIVE_ES_V1, 0, 0, OOA_UNSUPPORTED);
    }
#else
    CHECK(!high_rate);
#endif
    const uint32_t clone = OOA_DTS_NATIVE_CORE | OOA_SCENE_CLONEABLE;
    if (api.abi_minor < 18) {
        capability(OOA_CAP_DTS_DECODE, clone, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_VQ, OOA_UNSUPPORTED);
        CHECK(!vq);
    } else {
        CHECK(capability(OOA_CAP_DTS_DECODE, clone, OOA_OK) == enabled);
        CHECK(capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_VQ, OOA_OK) == vq);
        reject_config(OOA_DTS_AUTO, OOA_SCENE_CLONEABLE, 0, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_VQ | OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_VQ | OOA_SCENE_CLONEABLE, OOA_UNSUPPORTED);
        capability(OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_NATIVE_VQ, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_CORE_V1, OOA_DTS_NATIVE_VQ, 0, OOA_UNSUPPORTED);
        reject_config(OOA_DTS_NATIVE_CORE_V1, clone, 0, OOA_UNSUPPORTED);
    }
    if (api.abi_minor < 17) {
        capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
        CHECK(argc == 1);
        return 0;
    }
    CHECK(capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_CORE, OOA_OK) == enabled);
    capability(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_CORE | OOA_DTS_HD_EXPANDED_SOURCES, OOA_UNSUPPORTED);
    capability(OOA_CAP_DTS_FIXED_HEIGHTS, OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
    capability(OOA_CAP_DTS_UHD_OBJECTS, OOA_DTS_NATIVE_CORE, OOA_UNSUPPORTED);
    const uint32_t compatibility = capability(OOA_CAP_DTS_DECODE, 0, OOA_OK);
    CHECK(capability(OOA_CAP_DTS_DECODE, OOA_SCENE_CLONEABLE, OOA_OK) == compatibility);
    CHECK(capability(OOA_CAP_DTS_FIXED_HEIGHTS, 0, OOA_OK) == compatibility);
    CHECK(capability(OOA_CAP_DTS_DECODE, OOA_DTS_HD_EXPANDED_SOURCES, OOA_OK) == compatibility);
    if (!compatibility) reject_config(OOA_DTS_AUTO, 0, 0, OOA_UNSUPPORTED);
    for (unsigned p = OOA_DTS_NATIVE_CORE_V1; p <= OOA_DTS_NATIVE_FIXED_HEIGHTS_V1; ++p) {
        reject_config(p, OOA_DTS_NATIVE_CORE, 0, OOA_UNSUPPORTED);
        reject_config(p, OOA_DTS_HD_EXPANDED_SOURCES, 0, OOA_UNSUPPORTED);
        reject_config(p, OOA_DTS_SELECT_OBJECTS, 1, OOA_UNSUPPORTED);
        if (enabled) reject_config(p, 0, 1, OOA_INVALID_ARGUMENT);
        else reject_config(p, 0, 0, OOA_UNSUPPORTED);
    }
#if OOA_ABI_MINOR >= 41
    if (api.abi_minor >= 41) {
        if (enabled) dual_mono(argv[1]);
        else {
            reject_config(OOA_DTS_NATIVE_MONO_A_V1, 0, 0, OOA_UNSUPPORTED);
            reject_config(OOA_DTS_NATIVE_MONO_B_V1, 0, 0, OOA_UNSUPPORTED);
        }
    }
#endif
    if (!enabled) return 0;
#if OOA_ABI_MINOR >= 19
    // FFmpeg 9.1 -flags +bitexact. Last channel, first/middle/last sample in Q23.
    const int high[3][3] = {{-3, 388409, -145}, {-2, 20773, -11}, {-201, 890168, -240}};
    const int back[3][3] = {{-11, 1444049, -703782}, {-776561, 777113, -139283}, {-121302, 116693, -91316}};
    if (high_rate) core_extension(argv[1], "x96.dts", OOA_DTS_NATIVE_96_24_V1, OOA_DTS_96_24, 1, high);
    if (api.abi_minor >= 19) core_extension(argv[1], "xch.dts", OOA_DTS_NATIVE_ES_V1, OOA_DTS_ES, 7, back);
#if OOA_ABI_MINOR >= 20
    const int right[3][3] = {{-10, 616048, 1645367}, {1486757, 1584882, 1741625}, {1569868, 1492608, 1652756}};
    if (hra) core_extension(argv[1], "hra.dts", OOA_DTS_NATIVE_HRA_V1, OOA_DTS_HD_HRA, 2, right);
#endif
#endif
    core(argv[1], 0);
    if (vq) {
        core(argv[1], 1);
    } else if (api.abi_minor >= 18) {
        load(argv[1], "adpcm.dts");
        ooa_dts_reader* reader = create(OOA_DTS_NATIVE_CORE_V1, OOA_ACCESS_UNIT);
        reject_packet(reader, size / 3, OOA_STAGE_BASE);
        api.dts_destroy(reader);
    }
    fixed_heights(argv[1], compatibility);
    const struct hd_case cases[] = {
        {"d3.dts", 12, 4, OOA_DTS_FOLD_EXPLICIT, 0, 2},
        {"d0-51.dts", 6, 1, OOA_DTS_FOLD_EXPLICIT, 0, 2},
        {"d1-position.dts", 12, 2, OOA_DTS_FOLD_POSITION, 3, 2},
        {"d0-lcr.dts", 12, 3, OOA_DTS_FOLD_COMPONENTS, 0, 2},
        {"d4-history.dts", 12, 5, OOA_DTS_FOLD_MIXED, 0x12, 8},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); ++i) hd(argv[1], &cases[i], compatibility);
    return 0;
}

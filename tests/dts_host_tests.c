// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

enum { units = 3, samples = 512, capacity = 65536 };
static const uint64_t epoch = UINT64_C(0x100000007), origin = UINT64_C(0x20000001d);
static const uint32_t roles[] = {
    OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE, OOA_SIDE_LEFT, OOA_SIDE_RIGHT,
    OOA_REAR_LEFT, OOA_REAR_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT};
static ooa_api_v1 api;

static uint32_t load(const char* dir, const char* name, uint8_t* data, size_t limit) {
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s", dir, name);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    FILE* file = fopen(path, "rb");
    CHECK(file);
    const uint32_t size = (uint32_t)fread(data, 1, limit, file);
    CHECK(size && feof(file) && !ferror(file) && fclose(file) == 0);
    return size;
}

static int supported(uint32_t feature) {
    const ooa_capability_query q = {.struct_size = sizeof(q), .feature = feature};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&q, &info) == OOA_OK);
    return info.supported != 0;
}

static ooa_dts_reader* create_with_flags(uint32_t mode, uint32_t presentation, uint32_t flags) {
    const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .required_flags = flags, .input_mode = mode,
                                .presentation = presentation, .epoch = epoch, .start_sample = -samples,
                                .source_byte_offset = origin};
    ooa_dts_reader* r = NULL;
    CHECK(api.dts_create(&cfg, &r) == OOA_OK && r);
    return r;
}

static ooa_dts_reader* create(uint32_t mode, uint32_t presentation) {
    return create_with_flags(mode, presentation, 0);
}

static ooa_signal_view signal_at(const ooa_frame* f, uint32_t channel) {
    ooa_signal_view signal = {.struct_size = sizeof(signal)};
    CHECK(api.frame_signal(f, channel, &signal) == OOA_OK);
    CHECK(signal.samples && signal.sample_count == samples && signal.sample_stride == 1);
    return signal;
}

static void audible(const float* pcm, uint32_t count) {
    int active = 0;
    for (uint32_t i = 0; i < count; ++i) {
        CHECK(isfinite(pcm[i]));
        active |= pcm[i] != 0;
    }
    CHECK(active);
}

static void verify_bed(const ooa_frame* f, uint32_t channels) {
    static const uint32_t roles51[] = {
        OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    const uint32_t* expected = channels == 6 ? roles51 : roles;
    ooa_element_view bed = {.struct_size = sizeof(bed)};
    CHECK(api.frame_element(f, 0, &bed) == OOA_OK && bed.kind == OOA_DIRECT_SPEAKERS && bed.element_id == 1);
    CHECK(bed.signal_count == channels && bed.signal_ids && bed.speakers.count == channels);
    CHECK(bed.speakers.data && bed.speakers.stride >= sizeof(ooa_speaker));
    for (uint32_t c = 0; c < channels; ++c) {
        const ooa_speaker* speaker = (const void*)((const uint8_t*)bed.speakers.data + c * bed.speakers.stride);
        const ooa_signal_view signal = signal_at(f, c);
        CHECK(speaker->role == expected[c] && bed.signal_ids[c] == signal.signal_id);
        audible(signal.samples, samples);
    }
}

static void verify(const ooa_frame* f, uint32_t index, uint32_t bytes, uint32_t channels) {
    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(f, &info) == OOA_OK && info.profile == OOA_SCENE_PROFILE);
    CHECK(info.epoch == epoch && info.start_sample == ((int64_t)index - 1) * samples);
    CHECK(info.source_known && info.access_unit == index && info.source_byte_offset == origin + index * bytes);
    CHECK(info.sample_count == samples && info.sample_rate == 48000);
    CHECK(info.intent == OOA_BASE_AUDIO && info.element_count == 1 && info.signal_count == channels);
    ooa_dts_info details = {.struct_size = sizeof(details)};
    CHECK(api.dts_frame_info(f, &details) == OOA_OK && details.access_unit_bytes == bytes);
    CHECK(details.profile == (channels == 2 ? OOA_DTS_CORE : OOA_DTS_HD_MA_X));
    CHECK(details.standard_heights == (channels == 12) && !details.compatibility_fallback);
#if OOA_ABI_MINOR >= 14
    if (api.abi_minor >= 14)
        CHECK(details.written_size >= offsetof(ooa_dts_info, hd_fold) + sizeof(details.hd_fold) &&
              details.hd_fold == OOA_DTS_FOLD_NONE);
#endif
#if OOA_ABI_MINOR >= 15
    if (api.abi_minor >= 15)
        CHECK(details.written_size >= offsetof(ooa_dts_info, hd_position_mask) + sizeof(details.hd_position_mask) &&
              !details.hd_declarations && !details.hd_position_mask);
#endif
#if OOA_ABI_MINOR >= 16
    if (api.abi_minor >= 16)
        CHECK(details.written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(details.hd_au_flags) &&
              !details.hd_au_flags);
#endif
    verify_bed(f, channels);
    /* First signed 24-bit samples from dts_audio.hpp in playback order,
       with and without the four -3 dB height contributions. */
    static const int folded[] = {2602, 3903, 1301, 5204, 6505, 7806, 9107, 10408};
    static const int full[] = {-5677, -5296, 1301, 5204, 6505, 7806, -1012, -631, 11709, 13010, 14311, 15612};
    if (channels > 2)
        for (uint32_t c = 0; c < channels; ++c)
            CHECK(signal_at(f, c).samples[0] * 8388608.0 == (channels == 12 ? full[c] : folded[c]));
}

static void render(const ooa_frame* frame, uint32_t layout) {
    const uint32_t channels = layout == OOA_BINAURAL ? 2 : 12;
    const ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE,
                                   .sample_rate = 48000, .epoch = epoch, .layout = layout};
    ooa_renderer* r = NULL;
    CHECK(api.renderer_create(&cfg, &r) == OOA_OK && r);
    float pcm[12][samples] = {0};
    float* planes[12];
    for (uint32_t c = 0; c < channels; ++c) planes[c] = pcm[c];
    const ooa_audio_buffer buffer = {sizeof(buffer), channels, samples, planes, NULL};
    ooa_render_result out = {.struct_size = sizeof(out)};
    CHECK(api.renderer_process(r, frame, &buffer, &out) == OOA_OK);
    CHECK(out.epoch == epoch && out.start_sample == -samples && out.output_frames == samples);
    if (layout == OOA_7_1_4) {
        for (uint32_t c = 0; c < channels; ++c) {
            ooa_speaker_view target = {.struct_size = sizeof(target)};
            CHECK(api.renderer_speaker(r, c, &target) == OOA_OK && target.speaker.role == roles[c]);
            CHECK(memcmp(pcm[c], signal_at(frame, c).samples, sizeof(pcm[c])) == 0);
        }
    } else {
        CHECK(out.delay_samples == 255);
        CHECK(api.renderer_drain(r, &out) == OOA_NEED_OUTPUT && out.required_frames);
        const uint32_t tail = out.required_frames;
        float* ears[] = {calloc(tail, sizeof(float)), calloc(tail, sizeof(float))};
        CHECK(ears[0] && ears[1]);
        const ooa_audio_buffer rest = {sizeof(rest), 2, tail, ears, NULL};
        CHECK(api.renderer_drain_audio(r, &rest, &out) == OOA_OK);
        CHECK(out.filter_tail && out.output_frames == tail && out.start_sample == 0);
        for (uint32_t c = 0; c < 2; ++c) {
            audible(pcm[c], samples);
            audible(ears[c], tail);
            free(ears[c]);
        }
    }
    CHECK(api.renderer_drain(r, &out) == OOA_END);
    api.renderer_destroy(r);
}

static ooa_frame* packet(ooa_dts_reader* r, const uint8_t* data, uint32_t size) {
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(r, data, size, &used, &frame) == OOA_OK && used == size && frame);
    return frame;
}

static void compare(const uint8_t* data, uint32_t size, uint32_t channels) {
    CHECK(size % units == 0);
    const uint32_t bytes = size / units;
    const uint32_t presentation = channels == 8 ? OOA_DTS_COMPATIBILITY_BED : OOA_DTS_AUTO;
    ooa_dts_reader* r = create(OOA_ACCESS_UNIT, presentation);
    ooa_frame* reference[units];
    for (uint32_t i = 0; i < units; ++i) reference[i] = packet(r, data + i * bytes, bytes);
    ooa_frame* f = reference[0];
    CHECK(api.dts_finish(r, &f) == OOA_END && !f);
    CHECK(api.dts_reset(r, epoch + 1, 0, 0) == OOA_OK);
    api.dts_destroy(r);
    for (uint32_t i = 0; i < units; ++i) verify(reference[i], i, bytes, channels);
    if (channels == 12) {
        if (supported(OOA_CAP_SCENE_RENDER)) render(reference[0], OOA_7_1_4);
        if (supported(OOA_CAP_SCENE_BINAURAL)) render(reference[0], OOA_BINAURAL);
    }

    const uint32_t chunks[] = {1, bytes - 1, size};
    for (uint32_t k = 0; k < sizeof(chunks) / sizeof(chunks[0]); ++k) {
        r = create(OOA_BYTE_STREAM, presentation);
        uint32_t offset = 0, index = 0;
        for (;;) {
            ooa_status status;
            f = reference[0];
            if (offset < size) {
                const uint32_t count = size - offset < chunks[k] ? size - offset : chunks[k];
                uint32_t used;
                status = api.dts_push(r, data + offset, count, &used, &f);
                CHECK(used && used <= count);
                offset += used;
                if (status == OOA_NEED_INPUT) {
                    CHECK(!f && used == count);
                    continue;
                }
            } else {
                status = api.dts_finish(r, &f);
                if (status == OOA_END) {
                    CHECK(!f && index == units);
                    break;
                }
            }
            CHECK(status == OOA_OK && f && index < units);
            verify(f, index, bytes, channels);
            for (uint32_t c = 0; c < channels; ++c) {
                const ooa_signal_view expected = signal_at(reference[index], c), actual = signal_at(f, c);
                CHECK(expected.signal_id == actual.signal_id);
                CHECK(memcmp(expected.samples, actual.samples, samples * sizeof(float)) == 0);
            }
            api.frame_release(f);
            ++index;
        }
        api.dts_destroy(r);
    }
    for (uint32_t i = 0; i < units; ++i) api.frame_release(reference[i]);
}

static void truncated(const uint8_t* data, uint32_t bytes) {
    /* Finish one byte short of the second Core, after the reader has
       already accepted part of its sync as lookahead for the first AU. */
    ooa_dts_reader* r = create(OOA_BYTE_STREAM, OOA_DTS_AUTO);
    ooa_frame* f = NULL;
    const uint32_t size = 2 * bytes - 1;
    uint32_t used;
    CHECK(api.dts_push(r, data, size, &used, &f) == OOA_OK && f && used > bytes && used < size);
    api.frame_release(f);
    const uint32_t rest = size - used;
    CHECK(api.dts_push(r, data + used, rest, &used, &f) == OOA_NEED_INPUT && used == rest && !f);
    CHECK(api.dts_finish(r, &f) == OOA_TRUNCATED && !f);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(r, &d) == OOA_OK && d.status == OOA_TRUNCATED && d.stage == OOA_STAGE_FRAMING);
    CHECK(d.byte_known && d.source_byte_offset == origin + bytes && d.au_known && d.access_unit == 1);
    CHECK(d.sample_known && d.sample == 0);
    api.dts_destroy(r);
}

static void recovery(const uint8_t* first, uint32_t bytes, const uint8_t* residual, uint32_t size) {
    ooa_dts_reader* r = create(OOA_ACCESS_UNIT, OOA_DTS_AUTO);
    ooa_frame* f = NULL;
    uint32_t used;
    /* Packet mode requires one AU. Report the first extra byte and
       retain the failure until reset. */
    CHECK(api.dts_push(r, first, 2 * bytes, &used, &f) == OOA_CORRUPT && used == 2 * bytes && !f);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(r, &d) == OOA_OK && d.status == OOA_CORRUPT && d.epoch == epoch);
    CHECK(d.stage == OOA_STAGE_FRAMING && d.byte_known && d.source_byte_offset == origin + bytes);
    CHECK(d.au_known && d.access_unit == 0 && d.sample_known && d.sample == -samples);
    CHECK(api.dts_push(r, first, bytes, &used, &f) == OOA_INVALID_STATE && !used && !f);
    CHECK(api.dts_reset(r, epoch + 1, 123, 456) == OOA_OK);
    CHECK(api.dts_diagnostic(r, &d) == OOA_OK && d.status == OOA_OK);
    api.frame_release(packet(r, first, bytes));
    f = packet(r, residual, size);
    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(f, &info) == OOA_OK && info.epoch == epoch + 1 && info.start_sample == 123 + samples);
    CHECK(info.source_byte_offset == 456 + bytes && info.signal_count == 12);
    ooa_dts_info details = {.struct_size = sizeof(details)};
    CHECK(api.dts_frame_info(f, &details) == OOA_OK && details.standard_heights && !details.compatibility_fallback);
    api.frame_release(f);
    api.dts_destroy(r);

    /* The first XLL set carries a signed ramp residual on centre.
       At a cold start both presentations use the same zero-state Core. */
    r = create(OOA_ACCESS_UNIT, OOA_DTS_AUTO);
    ooa_frame* core = packet(r, residual, 192);
    const float* reference = signal_at(core, 2).samples;
    audible(reference, samples);
    api.dts_destroy(r);
    for (uint32_t p = OOA_DTS_AUTO; p <= OOA_DTS_COMPATIBILITY_BED; ++p) {
        r = create(OOA_ACCESS_UNIT, p);
        f = packet(r, residual, size);
        CHECK(api.frame_info(f, &info) == OOA_OK && info.signal_count == (p == OOA_DTS_AUTO ? 12u : 8u));
        CHECK(api.dts_frame_info(f, &details) == OOA_OK && details.profile == OOA_DTS_HD_MA_X);
        CHECK(details.standard_heights == (p == OOA_DTS_AUTO) && !details.compatibility_fallback);
        const float* centre = signal_at(f, 2).samples;
        for (int i = 0; i < samples; ++i)
            CHECK((centre[i] - reference[i]) * 8388608.0 == (i % 2 ? -1301 - i : 1301 + i));
        api.frame_release(f);
        api.dts_destroy(r);
    }
    api.frame_release(core);
}

#if OOA_ABI_MINOR >= 12
static void preroll(const uint8_t* first, uint32_t bytes, const uint8_t* residual, uint32_t size) {
    ooa_dts_reader* r = create(OOA_ACCESS_UNIT, OOA_DTS_AUTO);
    CHECK(api.dts_preroll && api.dts_preroll(r, NULL, 0) == OOA_INVALID_ARGUMENT);
    /* Both inputs carry the same Core. An independent first bed and
       a residual first bed must establish identical filter history. */
    api.frame_release(packet(r, first, bytes));
    ooa_frame* ref = packet(r, residual, size);
    CHECK(api.dts_preroll(r, first, bytes) == OOA_INVALID_STATE);
    CHECK(api.dts_reset(r, epoch, -samples, origin) == OOA_OK);
    CHECK(api.dts_preroll(r, residual, size) == OOA_OK);
    ooa_frame* f = packet(r, residual, size);
    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(f, &info) == OOA_OK && info.signal_count == 12);
    CHECK(info.epoch == epoch && info.start_sample == -samples && info.source_byte_offset == origin);
    CHECK(info.sequence == 0 && info.access_unit == 0 && info.source_known);
    ooa_dts_info details = {.struct_size = sizeof(details)};
    CHECK(api.dts_frame_info(f, &details) == OOA_OK && details.standard_heights && !details.compatibility_fallback);
    api.dts_destroy(r);
    for (unsigned c = 0; c < 12; ++c)
        CHECK(!memcmp(signal_at(f, c).samples, signal_at(ref, c).samples, samples * sizeof(float)));
    api.frame_release(f);
    api.frame_release(ref);

    r = create(OOA_BYTE_STREAM, OOA_DTS_AUTO);
    uint32_t used = 0;
    CHECK(api.dts_push(r, first, 3, &used, &f) == OOA_NEED_INPUT && used == 3 && !f);
    CHECK(api.dts_preroll(r, residual, size) == OOA_INVALID_STATE);
    CHECK(api.dts_reset(r, epoch, -samples, origin) == OOA_OK);
    /* Two contiguous AUs in a single preroll call are not one packet. */
    CHECK(api.dts_preroll(r, first, 2 * bytes) == OOA_CORRUPT);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(r, &d) == OOA_OK && d.stage == OOA_STAGE_FRAMING);
    CHECK(d.epoch == epoch && !d.byte_known && !d.au_known && !d.sample_known);
    CHECK(api.dts_preroll(r, first, bytes) == OOA_INVALID_STATE);
    CHECK(api.dts_reset(r, epoch, -samples, origin) == OOA_OK);
    CHECK(api.dts_preroll(r, first, bytes) == OOA_OK);
    CHECK(api.dts_finish(r, &f) == OOA_END && !f);
    CHECK(api.dts_preroll(r, first, bytes) == OOA_INVALID_STATE);
    api.dts_destroy(r);
}
#endif

#if OOA_ABI_MINOR >= 13
static void hd_capability(int enabled, uint32_t minor, uint32_t presentation, uint32_t flag) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
                              .required_flags = flag};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < minor) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == (uint32_t)enabled);
    q.required_flags = flag | OOA_SCENE_CLONEABLE;
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == (uint32_t)enabled);
    q.required_flags = flag | OOA_DTS_SELECT_OBJECTS;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.required_flags = flag | OOA_DTS_MODE1_SCENE;
    if (q.required_flags != flag) CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = presentation};
    ooa_dts_reader* reader = NULL;
    if (!enabled) CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.required_flags = flag;
#if OOA_ABI_MINOR >= 15
    if (flag == OOA_DTS_HD_EXPANDED_SOURCES) {
        q.required_flags = flag | OOA_DTS_HD_OBJECT_SCENE;
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        if (enabled) {
            cfg.object_count = 1;
            CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
            cfg.object_count = 0;
        } else CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        cfg.required_flags |= OOA_DTS_SELECT_OBJECTS;
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        cfg.required_flags = flag;
        for (cfg.presentation = OOA_DTS_AUTO; cfg.presentation < OOA_DTS_HD_OBJECTS_V1; ++cfg.presentation)
            CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        return;
    }
#endif
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.required_flags = OOA_DTS_SELECT_OBJECTS;
    cfg.object_count = 1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
}

struct hd_case {
    const char* file;
    unsigned count, channels;
    enum { rows, positional, components, mixed } fold;
};

static uint32_t position_mask(const struct hd_case* test) {
    return test->fold == mixed ? 0x12u : test->fold == positional ? 3u : 0u;
}

#if OOA_ABI_MINOR >= 14
static void verify_fold(const ooa_dts_info* info, const struct hd_case* test) {
    if (api.abi_minor < 14) return;
    CHECK(info->written_size >= offsetof(ooa_dts_info, hd_fold) + sizeof(info->hd_fold));
    if (test->fold == rows) CHECK(info->hd_fold == OOA_DTS_FOLD_EXPLICIT);
    if (test->fold == positional) CHECK(info->hd_fold == OOA_DTS_FOLD_POSITION);
#if OOA_ABI_MINOR >= 15
    if (api.abi_minor < 15) return;
    CHECK(info->written_size >= offsetof(ooa_dts_info, hd_position_mask) + sizeof(info->hd_position_mask));
    if (test->fold == components) CHECK(info->hd_fold == OOA_DTS_FOLD_COMPONENTS);
    if (test->fold == mixed) CHECK(info->hd_fold == OOA_DTS_FOLD_MIXED);
    CHECK(info->hd_declarations == (test->fold == components ? 1 : test->count));
    CHECK(info->hd_position_mask == position_mask(test));
#endif
#if OOA_ABI_MINOR >= 16
    if (api.abi_minor >= 16)
        CHECK(info->written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(info->hd_au_flags) &&
              info->hd_au_flags == OOA_DTS_HD_STATIC_FIELDS);
#endif
}
#endif

static uint32_t verify_hd(const ooa_frame* f, const struct hd_case* test, unsigned au, uint32_t offset) {
    const unsigned count = test->count, channels = test->channels;
    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(f, &info) == OOA_OK && info.profile == OOA_SCENE_PROFILE);
    CHECK(info.intent == OOA_COMPLETE_SCENE && info.base_decoded && info.scene_bound);
    CHECK(info.sample_count == samples && info.sample_rate == 48000);
    CHECK(info.epoch == epoch && info.start_sample == ((int64_t)au - 1) * samples);
    CHECK(info.source_known && info.access_unit == au && info.source_byte_offset == origin + offset);
    CHECK(info.signal_count == channels + count && info.element_count == 1 + count && info.update_count == count);
    ooa_dts_info details = {.struct_size = sizeof(details)};
    CHECK(api.dts_frame_info(f, &details) == OOA_OK && details.access_unit_bytes && !details.compatibility_fallback);
    CHECK(details.standard_heights == (channels == 12));
    CHECK(details.profile == (count >= 4 ? OOA_DTS_HD_MA : OOA_DTS_HD_MA_X_IMAX));
#if OOA_ABI_MINOR >= 14
    verify_fold(&details, test);
#endif
    for (unsigned word = 0; word < 8; ++word) {
        const unsigned mask = word ? 0 : (1u << count) - 1;
        CHECK(details.available_ids[word] == mask && details.active_ids[word] == mask);
    }
    verify_bed(f, channels);
    for (unsigned i = 0; i < count; ++i) {
        const ooa_signal_view signal = signal_at(f, channels + i);
        ooa_element_view object = {.struct_size = sizeof(object)};
        CHECK(api.frame_element(f, 1 + i, &object) == OOA_OK && object.kind == OOA_OBJECT);
        CHECK(object.element_id == 0x100 + i && object.signal_count == 1 && object.signal_ids);
        CHECK(object.signal_ids[0] == object.element_id && signal.signal_id == object.element_id);
        /* Signed linear point vectors in dts_mode1.hpp. D1 uses 20-bit precision. */
        for (unsigned t = 0; t < samples; ++t) {
            const int value = (int)((i + 1) * 701 + t + 187 * au);
            CHECK(signal.samples[t] * (count == 2 ? 524288.0 : 8388608.0) == ((t >> i) & 1 ? -value : value));
        }
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(f, i, &u) == OOA_OK && u.element_id == object.element_id);
        CHECK(u.kind == OOA_PHYSICAL_LINEAR && u.activation == OOA_INITIAL && u.absolute_time_known);
        CHECK(u.begin_sample == info.start_sample && u.end_sample == u.begin_sample);
        CHECK(u.first.gain == 1 && u.last.gain == 1);
        const ooa_vec3 p = u.first.position;
        CHECK(p.x == u.last.position.x && p.y == u.last.position.y && p.z == u.last.position.z);
        const int derived = (position_mask(test) >> i) & 1;
        if (test->fold == components) {
            const double x[] = {0, -0.5, 0.5};
            CHECK(fabs(p.x - x[i]) < 1e-12 && fabs(p.y - (i ? sqrt(0.75) : 1)) < 1e-12 && p.z == 0);
        } else if (i == 0 || derived) {
            const double degree = acos(-1.0) / 180.0;
            const double explicit_azimuth = au ? (channels == 6 ? -30 : -110) : 0;
            const double azimuth = derived ? (i + 1 == count ? 1 : -1) * (au ? 30 : 34.5) : explicit_azimuth;
            const double elevation = au ? 0 : derived ? 12 : 25.5;
            CHECK(fabs(p.x - sin(azimuth * degree) * cos(elevation * degree)) < 1e-12);
            CHECK(fabs(p.y - cos(azimuth * degree) * cos(elevation * degree)) < 1e-12);
            CHECK(fabs(p.z - sin(elevation * degree)) < 1e-12);
        }
    }
    return details.access_unit_bytes;
}

static void render_hd(ooa_frame* const frames[2], const struct hd_case* test) {
    ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE,
                             .sample_rate = 48000, .epoch = epoch, .layout = OOA_STEREO};
    ooa_renderer* renderer = NULL;
    float pcm[12][samples];
    float* planes[12];
    for (unsigned c = 0; c < 12; ++c) planes[c] = pcm[c];
    ooa_audio_buffer buffer = {sizeof(buffer), 2, samples, planes, NULL};
    ooa_render_result result = {.struct_size = sizeof(result)};
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK);
    CHECK(api.renderer_process(renderer, frames[0], &buffer, &result) == OOA_UNSUPPORTED);
    CHECK(!result.committed_frames && !result.output_frames);
    api.renderer_destroy(renderer);

    cfg.layout = test->channels == 6 ? OOA_5_1 : OOA_7_1_4;
    buffer.channel_count = test->channels;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK);
    for (unsigned au = 0; au < 2; ++au) {
        CHECK(api.renderer_process(renderer, frames[au], &buffer, &result) == OOA_OK);
        CHECK(result.output_frames == samples && result.start_sample == ((int64_t)au - 1) * samples);
        if (test->channels == 6 || test->fold == positional || test->fold == components) {
            /* Each component stays on C, L or R. The other two fixtures
               put their points on front speakers in the second AU. */
            if (!au && test->fold != components) continue;
            for (unsigned c = 0; c < test->channels; ++c) {
                const float* bed = signal_at(frames[au], c).samples;
                const unsigned index = test->fold == components ? (c + 1) % 3 : c;
                const float* point = c < test->count ? signal_at(frames[au], test->channels + index).samples : NULL;
                for (unsigned t = 0; t < samples; ++t)
                    CHECK(fabs(pcm[c][t] - (bed[t] + (point ? point[t] : 0))) < 1e-8);
            }
            continue;
        }
        /* Subtract the 12-channel bed. The remaining mono point has unit
           gain and moves from the front height pair to the left surrounds. */
        const float* point = signal_at(frames[au], 12).samples;
        const float* bed[12];
        for (unsigned c = 0; c < 12; ++c) bed[c] = signal_at(frames[au], c).samples;
        for (unsigned t = 0; t < samples; ++t) {
            double power = 0;
            for (unsigned c = 0; c < 12; ++c) {
                const double gain = (pcm[c][t] - bed[c][t]) / point[t];
                if (au ? c == 4 || c == 6 : c == 8 || c == 9) CHECK(gain > 0);
                else if (au || c == 3) CHECK(fabs(gain) < 1e-5);
                power += gain * gain;
            }
            CHECK(fabs(power - 1) < 1e-5);
        }
    }
    api.renderer_destroy(renderer);
}

static void reject_hd(uint32_t presentation, const uint8_t* data, uint32_t length) {
    ooa_dts_reader* strict = create(OOA_ACCESS_UNIT, presentation);
    ooa_frame* out = NULL;
    uint32_t used;
    CHECK(api.dts_push(strict, data, length, &used, &out) == OOA_UNSUPPORTED && !out);
    api.dts_destroy(strict);
}

static ooa_frame* next_hd(ooa_dts_reader* stream, const uint8_t* data, uint32_t size, uint32_t* received) {
    ooa_frame* frame = NULL;
    while (*received < size) {
        const uint32_t n = size - *received < 113 ? size - *received : 113;
        uint32_t used;
        const ooa_status status = api.dts_push(stream, data + *received, n, &used, &frame);
        CHECK(used && used <= n);
        *received += used;
        if (status == OOA_OK && frame) return frame;
        CHECK(status == OOA_NEED_INPUT && !frame && used == n);
    }
    CHECK(api.dts_finish(stream, &frame) == OOA_OK && frame);
    return frame;
}

static void hd_scenes(const char* dir, const uint8_t* fixed, uint32_t bytes, uint32_t presentation, uint32_t flags) {
    ooa_dts_reader* packets = create_with_flags(OOA_ACCESS_UNIT, presentation, flags);
    ooa_frame* out = NULL;
    uint32_t used;
    CHECK(api.dts_push(packets, fixed, bytes, &used, &out) == OOA_UNSUPPORTED && !out);
    ooa_diagnostic diag = {.struct_size = sizeof(diag)};
    CHECK(api.dts_diagnostic(packets, &diag) == OOA_OK && diag.stage == OOA_STAGE_RECONSTRUCTION);
    CHECK(diag.status == OOA_UNSUPPORTED && diag.au_known && diag.access_unit == 0);
    CHECK(diag.epoch == epoch && diag.sample_known && diag.sample == -samples);
    CHECK(diag.byte_known && diag.source_byte_offset >= origin && diag.source_byte_offset < origin + bytes);
    ooa_dts_reader* copy = packets;
    CHECK(api.dts_clone(packets, epoch + 1, &copy) == OOA_INVALID_STATE && !copy);
    CHECK(api.dts_push(packets, fixed, bytes, &used, &out) == OOA_INVALID_STATE && !used && !out);
    CHECK(api.dts_reset(packets, epoch, -samples, origin) == OOA_OK);

    /* Keep the packet reader running across changes of object count and
       fold. The bed change to 5.1 starts a separate timeline. */
    const struct hd_case files[] = {
        {"d3.dts", 4, 12, rows}, {"d1.dts", 2, 12, rows}, {"d0.dts", 1, 12, rows},
        {"d1-position.dts", 2, 12, positional}, {"d0-lcr.dts", 3, 12, components},
        {"d4-mixed.dts", 5, 12, mixed}, {"d0-51.dts", 1, 6, rows}};
    uint8_t data[capacity];
    uint32_t base = 0, index = 0;
    for (unsigned k = 0; k < sizeof(files) / sizeof(files[0]); ++k) {
        const struct hd_case* test = &files[k];
        const unsigned count = test->count;
        const int extended = test->channels == 6 || test->fold != rows;
        const int expanded = test->fold == components || test->fold == mixed;
        if (extended && presentation == OOA_DTS_HD_MODE1_V1) continue;
        if (expanded && !flags) continue;
        if (test->channels == 6) {
            CHECK(api.dts_reset(packets, epoch, -samples, origin) == OOA_OK);
            base = index = 0;
        }
        const uint32_t size = load(dir, test->file, data, sizeof(data));
        ooa_dts_reader* stream = create_with_flags(OOA_BYTE_STREAM, presentation, flags);
        ooa_frame* frames[2];
        uint32_t received = 0, offset = 0;
        for (unsigned au = 0; au < 2; ++au) {
            frames[au] = next_hd(stream, data, size, &received);
            const uint32_t length = verify_hd(frames[au], test, au, offset);
            CHECK(length <= size - offset);
            if (!au) {
                /* The same XLLX packet keeps its compatible bed by default. */
                ooa_dts_reader* automatic = create(OOA_ACCESS_UNIT, OOA_DTS_AUTO);
                out = packet(automatic, data, length);
                ooa_frame_info bed = {.struct_size = sizeof(bed)};
                CHECK(api.frame_info(out, &bed) == OOA_OK && bed.intent == OOA_BASE_AUDIO);
                CHECK(bed.signal_count == (test->channels == 6 ? 6u : 8u));
                CHECK(bed.element_count == 1 && !bed.update_count);
                ooa_dts_info details = {.struct_size = sizeof(details)};
                CHECK(api.dts_frame_info(out, &details) == OOA_OK && !details.standard_heights);
                CHECK(!details.available_ids[0] && !details.active_ids[0]);
                api.frame_release(out);
                api.dts_destroy(automatic);
                if (extended) reject_hd(OOA_DTS_HD_MODE1_V1, data, length);
                if (expanded) reject_hd(presentation, data, length);
                if (!index) {
                    CHECK(api.dts_preroll(packets, data, length) == OOA_OK);
                    CHECK(api.dts_clone(packets, epoch + 1, &copy) == OOA_OK && copy && copy != packets);
                    api.dts_destroy(packets);
                    packets = copy;
                }
            }
            out = packet(packets, data + offset, length);
            ooa_frame_info info = {.struct_size = sizeof(info)};
            CHECK(api.frame_info(out, &info) == OOA_OK && info.signal_count == test->channels + count);
            CHECK(info.epoch == epoch + 1 && info.access_unit == index);
            CHECK(info.start_sample == ((int64_t)index - 1) * samples);
            CHECK(info.source_byte_offset == origin + base + offset);
            ooa_dts_info dts = {.struct_size = sizeof(dts)};
            CHECK(api.dts_frame_info(out, &dts) == OOA_OK && dts.active_ids[0] == (1u << count) - 1);
#if OOA_ABI_MINOR >= 14
            verify_fold(&dts, test);
#endif
            for (unsigned c = 0; c < info.signal_count; ++c)
                CHECK(!memcmp(signal_at(out, c).samples, signal_at(frames[au], c).samples, samples * sizeof(float)));
            api.frame_release(out);
            offset += length;
            ++index;
        }
        CHECK(received == size && offset == size && api.dts_finish(stream, &out) == OOA_END && !out);
        api.dts_destroy(stream);
        if ((count == 1 || test->fold == positional || test->fold == components) &&
            supported(OOA_CAP_SCENE_RENDER)) render_hd(frames, test);
        for (unsigned au = 0; au < 2; ++au) api.frame_release(frames[au]);
        base += size;
    }
    api.dts_destroy(packets);
}
#endif

#if OOA_ABI_MINOR >= 16
static void hd_history(const char* dir) {
    uint8_t data[3 * capacity];
    const uint32_t size = load(dir, "d4-history.dts", data, sizeof(data));
    ooa_dts_reader* stream = create_with_flags(OOA_BYTE_STREAM, OOA_DTS_HD_OBJECTS_V1, OOA_DTS_HD_EXPANDED_SOURCES);
    ooa_dts_reader* seek = create_with_flags(OOA_ACCESS_UNIT, OOA_DTS_HD_OBJECTS_V1, OOA_DTS_HD_EXPANDED_SOURCES);
    uint32_t received = 0, offset = 0;
    for (unsigned au = 0; au < 8; ++au) {
        ooa_frame* frame = next_hd(stream, data, size, &received);
        ooa_dts_info dts = {.struct_size = sizeof(dts)};
        CHECK(api.dts_frame_info(frame, &dts) == OOA_OK &&
              dts.written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(dts.hd_au_flags));
        const uint32_t expected = (au == 1 ? 0u : OOA_DTS_HD_STATIC_FIELDS) |
                                  (au == 2 ? OOA_DTS_HD_CORE_RESIDUAL : 0u);
        CHECK(dts.hd_au_flags == expected);
        const uint32_t bytes = dts.access_unit_bytes;
        CHECK(bytes && bytes <= size - offset);
        if (au < 2) {
            CHECK(api.dts_preroll(seek, data + offset, bytes) == OOA_OK);
        } else {
            /* The target carries its own mapping and still needs Core history. */
            ooa_frame* replay = packet(seek, data + offset, bytes);
            ooa_dts_info old = {.struct_size = offsetof(ooa_dts_info, hd_au_flags), .hd_au_flags = UINT32_MAX};
            CHECK(api.dts_frame_info(replay, &old) == OOA_OK && old.written_size == old.struct_size);
            CHECK(old.hd_position_mask == 0x12 && old.hd_au_flags == UINT32_MAX);
            for (unsigned c = 0; c < 17; ++c)
                CHECK(!memcmp(signal_at(frame, c).samples, signal_at(replay, c).samples, samples * sizeof(float)));
            api.frame_release(replay);
        }
        api.frame_release(frame);
        offset += bytes;
    }
    ooa_frame* end = NULL;
    CHECK(offset == size && received == size && api.dts_finish(stream, &end) == OOA_END && !end);
    api.dts_destroy(stream);
    api.dts_destroy(seek);
}
#endif

int main(int argc, char** argv) {
    CHECK(ooa_get_api(1, 8, sizeof(api), &api) == OOA_OK);
    CHECK(api.dts_create && api.dts_destroy && api.dts_push && api.dts_finish);
    CHECK(api.dts_reset && api.dts_diagnostic && api.dts_frame_info);
#if OOA_ABI_MINOR >= 13
    hd_capability(argc == 2, 13, OOA_DTS_HD_MODE1_V1, OOA_DTS_MODE1_SCENE);
#endif
#if OOA_ABI_MINOR >= 14
    hd_capability(argc == 2, 14, OOA_DTS_HD_OBJECTS_V1, OOA_DTS_HD_OBJECT_SCENE);
#endif
#if OOA_ABI_MINOR >= 15
    hd_capability(argc == 2, 15, OOA_DTS_HD_OBJECTS_V1, OOA_DTS_HD_EXPANDED_SOURCES);
#endif
    const ooa_capability_query clone = {.struct_size = sizeof(clone), .feature = OOA_CAP_DTS_DECODE,
                                        .required_flags = OOA_SCENE_CLONEABLE};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&clone, &info) == OOA_OK && info.supported == (argc == 2));
    if (argc == 1) {
        CHECK(!supported(OOA_CAP_DTS_DECODE) && !supported(OOA_CAP_DTS_FIXED_HEIGHTS));
        const ooa_dts_config cfg = {.struct_size = sizeof(cfg)};
        ooa_dts_reader* r = (void*)&api;
        CHECK(api.dts_create(&cfg, &r) == OOA_UNSUPPORTED && !r);
        return 0;
    }
    CHECK(argc == 2 && supported(OOA_CAP_DTS_DECODE) && supported(OOA_CAP_DTS_FIXED_HEIGHTS));
    uint8_t data[capacity], residual[capacity];
    const uint32_t core = load(argv[1], "core.dts", data, sizeof(data));
    compare(data, core, 2);
    truncated(data, core / units);
    const uint32_t fixed = load(argv[1], "fixed.dts", data, sizeof(data));
    compare(data, fixed, 12);
    compare(data, fixed, 8);
    const uint32_t size = load(argv[1], "residual.dts", residual, sizeof(residual));
    recovery(data, fixed / units, residual, size);
#if OOA_ABI_MINOR >= 12
    if (api.abi_minor >= 12) preroll(data, fixed / units, residual, size);
#endif
#if OOA_ABI_MINOR >= 13
    if (api.abi_minor >= 13) hd_scenes(argv[1], data, fixed / units, OOA_DTS_HD_MODE1_V1, 0);
#endif
#if OOA_ABI_MINOR >= 14
    if (api.abi_minor >= 14) hd_scenes(argv[1], data, fixed / units, OOA_DTS_HD_OBJECTS_V1, 0);
#endif
#if OOA_ABI_MINOR >= 15
    if (api.abi_minor >= 15) hd_scenes(argv[1], data, fixed / units, OOA_DTS_HD_OBJECTS_V1, OOA_DTS_HD_EXPANDED_SOURCES);
#endif
#if OOA_ABI_MINOR >= 16
    if (api.abi_minor >= 16) hd_history(argv[1]);
#endif
    return 0;
}

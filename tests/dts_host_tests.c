// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <math.h>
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

static uint32_t load(const char* dir, const char* name, uint8_t* data) {
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s", dir, name);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    FILE* file = fopen(path, "rb");
    CHECK(file);
    const uint32_t size = (uint32_t)fread(data, 1, capacity, file);
    CHECK(size && feof(file) && !ferror(file) && fclose(file) == 0);
    return size;
}

static int supported(uint32_t feature) {
    const ooa_capability_query q = {.struct_size = sizeof(q), .feature = feature};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&q, &info) == OOA_OK);
    return info.supported != 0;
}

static ooa_dts_reader* create(uint32_t mode, uint32_t presentation) {
    const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = mode, .presentation = presentation,
                                .epoch = epoch, .start_sample = -samples, .source_byte_offset = origin};
    ooa_dts_reader* r = NULL;
    CHECK(api.dts_create(&cfg, &r) == OOA_OK && r);
    return r;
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

static void verify(const ooa_frame* f, uint32_t index, uint32_t bytes, uint32_t channels) {
    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(f, &info) == OOA_OK && info.profile == OOA_SCENE_PROFILE);
    CHECK(info.epoch == epoch && info.start_sample == ((int64_t)index - 1) * samples);
    CHECK(info.source_known && info.access_unit == index && info.source_byte_offset == origin + index * bytes);
    CHECK(info.sample_count == samples && info.sample_rate == 48000);
    CHECK(info.element_count == 1 && info.signal_count == channels);
    ooa_dts_info details = {.struct_size = sizeof(details)};
    CHECK(api.dts_frame_info(f, &details) == OOA_OK && details.access_unit_bytes == bytes);
    CHECK(details.profile == (channels == 2 ? OOA_DTS_CORE : OOA_DTS_HD_MA_X));
    CHECK(details.standard_heights == (channels == 12) && !details.compatibility_fallback);
    ooa_element_view bed = {.struct_size = sizeof(bed)};
    CHECK(api.frame_element(f, 0, &bed) == OOA_OK && bed.kind == OOA_DIRECT_SPEAKERS);
    CHECK(bed.signal_count == channels && bed.signal_ids && bed.speakers.count == channels);
    CHECK(bed.speakers.data && bed.speakers.stride >= sizeof(ooa_speaker));
    /* First signed 24-bit samples from dts_audio.hpp in playback order,
       with and without the four -3 dB height contributions. */
    static const int folded[] = {2602, 3903, 1301, 5204, 6505, 7806, 9107, 10408};
    static const int full[] = {-5677, -5296, 1301, 5204, 6505, 7806, -1012, -631, 11709, 13010, 14311, 15612};
    for (uint32_t c = 0; c < channels; ++c) {
        const ooa_speaker* speaker = (const void*)((const uint8_t*)bed.speakers.data + c * bed.speakers.stride);
        const ooa_signal_view signal = signal_at(f, c);
        CHECK(speaker->role == roles[c] && bed.signal_ids[c] == signal.signal_id);
        audible(signal.samples, samples);
        if (channels > 2) CHECK(signal.samples[0] * 8388608.0 == (channels == 12 ? full[c] : folded[c]));
    }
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
    CHECK(api.dts_push(r, residual, size, &used, &f) == OOA_UNSUPPORTED && !f);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(r, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.epoch == epoch);
    CHECK(d.stage == OOA_STAGE_RECONSTRUCTION && d.byte_known && d.source_byte_offset == origin);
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

    r = create(OOA_ACCESS_UNIT, OOA_DTS_COMPATIBILITY_BED);
    f = packet(r, residual, size);
    CHECK(api.frame_info(f, &info) == OOA_OK && info.signal_count == 8);
    CHECK(api.dts_frame_info(f, &details) == OOA_OK && !details.standard_heights && details.compatibility_fallback);
    api.frame_release(f);
    api.dts_destroy(r);
}

#if OOA_ABI_MINOR >= 12
static void preroll(const uint8_t* first, uint32_t bytes, const uint8_t* residual, uint32_t size) {
    ooa_dts_reader* r = create(OOA_ACCESS_UNIT, OOA_DTS_AUTO);
    CHECK(api.dts_preroll && api.dts_preroll(r, NULL, 0) == OOA_INVALID_ARGUMENT);
    /* Both inputs carry the same Core. The independent bed on the first
       AU gives a continuous reference without a cold recovery output. */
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

int main(int argc, char** argv) {
    CHECK(ooa_get_api(1, 8, sizeof(api), &api) == OOA_OK);
    CHECK(api.dts_create && api.dts_destroy && api.dts_push && api.dts_finish);
    CHECK(api.dts_reset && api.dts_diagnostic && api.dts_frame_info);
    if (argc == 1) {
        CHECK(!supported(OOA_CAP_DTS_DECODE) && !supported(OOA_CAP_DTS_FIXED_HEIGHTS));
        const ooa_dts_config cfg = {.struct_size = sizeof(cfg)};
        ooa_dts_reader* r = (void*)&api;
        CHECK(api.dts_create(&cfg, &r) == OOA_UNSUPPORTED && !r);
        return 0;
    }
    CHECK(argc == 2 && supported(OOA_CAP_DTS_DECODE) && supported(OOA_CAP_DTS_FIXED_HEIGHTS));
    uint8_t data[capacity], residual[capacity];
    const uint32_t core = load(argv[1], "core.dts", data);
    compare(data, core, 2);
    truncated(data, core / units);
    const uint32_t fixed = load(argv[1], "fixed.dts", data);
    compare(data, fixed, 12);
    compare(data, fixed, 8);
    const uint32_t size = load(argv[1], "residual.dts", residual);
    recovery(data, fixed / units, residual, size);
#if OOA_ABI_MINOR >= 12
    if (api.abi_minor >= 12) preroll(data, fixed / units, residual, size);
#endif
    return 0;
}

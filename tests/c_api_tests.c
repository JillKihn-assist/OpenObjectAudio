// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>
#include <float.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                                                       \
    do {                                                                                                       \
        if (!(condition)) {                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                    \
            exit(1);                                                                                           \
        }                                                                                                      \
    } while (0)
#define INIT(type) {.struct_size = sizeof(type)}
#define ARRAY(data)                                                                                            \
    (ooa_array) { data, (uint32_t)(sizeof(data) / sizeof((data)[0])), sizeof((data)[0]) }
static ooa_api_v1 api;

static int supports(uint32_t feature) {
    ooa_capability_query query = {sizeof(query), feature, 0};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return info.supported;
}

static void test_prefix(void) {
    unsigned char storage[sizeof(ooa_api_v1) + 16];
    size_t partial = offsetof(ooa_api_v1, decoder_create) + 3;
    memset(storage, 0xcc, sizeof(storage));
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 0, (uint32_t)partial, storage) == OOA_OK);
    ooa_api_v1 copied = {0};
    memcpy(&copied, storage, partial);
    CHECK(copied.struct_size == partial && copied.written_size == offsetof(ooa_api_v1, decoder_create));
    CHECK(copied.required_size == sizeof(copied) && copied.query_capability);
    for (size_t i = copied.written_size; i < sizeof(storage); ++i)
        CHECK(storage[i] == 0xcc);
    memset(storage, 0xcc, sizeof(storage));
    CHECK(ooa_get_api(1, 0, sizeof(storage), storage) == OOA_OK);
    for (size_t i = sizeof(ooa_api_v1); i < sizeof(storage); ++i)
        CHECK(storage[i] == 0xcc);
    CHECK(ooa_get_api(55, 0, sizeof(copied), &copied) == OOA_ABI_MISMATCH && !copied.query_capability);
    CHECK(ooa_get_api(1, OOA_ABI_MINOR + 1, sizeof(copied), &copied) == OOA_ABI_MISMATCH &&
          !copied.renderer_create);

    ooa_capability_info info;
    memset(&info, 0xbf, sizeof(info));
    info.struct_size = offsetof(ooa_capability_info, library_version) + 1;
    ooa_capability_query query = {sizeof(query), OOA_CAP_REALTIME, 0};
    for (int i = 0; i < 2; i++) {
        CHECK(api.query_capability(&query, &info) == OOA_OK);
        CHECK(info.written_size == offsetof(ooa_capability_info, supported) + sizeof(info.supported));
        CHECK(!info.supported && info.required_size == sizeof(info));
        CHECK(*((unsigned char*)&info + offsetof(ooa_capability_info, library_version)) == 0xbf);
    }
    query.required_flags = 1;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
}

static void test_native_profiles(void) {
    ooa_capability_query q = INIT(ooa_capability_query);
    ooa_capability_info info = INIT(ooa_capability_info);
    q.feature = OOA_CAP_OAMD_RENDER;
    CHECK(api.query_capability(&q, &info) == OOA_OK);
    const int native = info.supported;
    CHECK(!native || (info.native_render_profile_known &&
                      info.native_render_profile == OOA_NATIVE_RENDER_S420_S448_V2));
    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.layout = OOA_5_1;
    cfg.sample_rate = 48000;
    cfg.profile = OOA_OAMD_PROFILE;
    q.native_profile_known = cfg.native_profile_known = 1;
    const uint32_t ids[] = {OOA_NATIVE_RENDER_S420_S448_V2, OOA_NATIVE_RENDER_OOA_ROOM_V1,
                            OOA_NATIVE_RENDER_S420_S448_V1, UINT32_MAX};
    ooa_renderer* renderer;
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        q.native_profile = cfg.native_profile = ids[i];
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.native_render_profile_known &&
              info.native_render_profile == ids[i] && info.supported == (native && i < 2));
        renderer = (void*)1;
        if (info.supported) {
            CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
            ooa_render_result result = INIT(ooa_render_result);
            CHECK(api.renderer_drain(renderer, &result) == OOA_END && result.native_profile_known &&
                  result.native_profile == ids[i]);
            api.renderer_destroy(renderer);
        } else
            CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
    }
    cfg.profile = OOA_SCENE_PROFILE;
    q.feature = OOA_CAP_SCENE_RENDER;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
    q.native_profile_known = cfg.native_profile_known = 2;
    CHECK(api.query_capability(&q, &info) == OOA_INVALID_ARGUMENT);
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    q.native_profile_known = cfg.native_profile_known = 1;
    q.struct_size = offsetof(ooa_capability_query, native_profile) + 3;
    cfg.struct_size = offsetof(ooa_render_config, native_profile) + 3;
    info.native_render_profile = 909;
    CHECK(api.query_capability(&q, &info) == OOA_ABI_MISMATCH && info.native_render_profile == 909);
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_ABI_MISMATCH && !renderer);
}

static void test_decoder(const char* fixture) {
    unsigned char data[128];
    FILE* file = fopen(fixture, "rb");
    CHECK(file && fread(data, 1, sizeof(data), file) == sizeof(data));
    fclose(file);
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.intent = OOA_BASE_AUDIO;
    config.epoch = 15;
    ooa_decoder* dec = (void*)1;
    if (!supports(OOA_CAP_DECODE)) {
        CHECK(api.decoder_create(&config, &dec) == OOA_UNSUPPORTED && !dec);
        return;
    }
    CHECK(api.decoder_create(&config, &dec) == OOA_OK);
    ooa_frame* frame = (void*)1;
    CHECK(api.decoder_receive(dec, &frame) == OOA_NEED_INPUT && !frame);
    ooa_input input = INIT(ooa_input);
    input.bytes = data;
    input.byte_count = sizeof(data);
    input.epoch = 15;
    input.offset_known = 1;
    input.source_byte_offset = 291;
    input.pts = (ooa_time){-1, {2, 1000}, 1, 0};
    input.dts = (ooa_time){-7, {1, 1000}, 1, 0};
    uint64_t consumed = 7;
    input.pts.time_base.den = 0;
    CHECK(api.decoder_push(dec, &input, &consumed) == OOA_INVALID_ARGUMENT && consumed == 0);
    input.pts.time_base.den = 1000;
    CHECK(api.decoder_push(dec, &input, &consumed) == OOA_OK && consumed == sizeof(data));
    memset(data, 0, sizeof(data));
    CHECK(api.decoder_finish(dec) == OOA_OK);
    CHECK(api.decoder_receive(dec, &frame) == OOA_CONFIG_CHANGED && !frame);
    ooa_stream_config pending = INIT(ooa_stream_config);
    CHECK(api.decoder_pending_config(dec, &pending) == OOA_OK && pending.sample_rate == 48000);
    CHECK(pending.speakers.count == 1 && ((const ooa_speaker*)pending.speakers.data)->role == OOA_CENTRE);
    CHECK(api.decoder_accept_config(dec, pending.config_id + 8, 15) == OOA_INVALID_ARGUMENT);
    CHECK(api.decoder_receive(dec, &frame) == OOA_CONFIG_CHANGED && !frame);
    CHECK(api.decoder_accept_config(dec, pending.config_id, 15) == OOA_OK);
    CHECK(api.decoder_receive(dec, &frame) == OOA_OK && frame);
    ooa_frame* empty = (void*)1;
    CHECK(api.decoder_receive(dec, &empty) == OOA_END && !empty);
    CHECK(api.decoder_reset(dec, 33) == OOA_OK && api.decoder_receive(dec, &empty) == OOA_NEED_INPUT);
    api.frame_retain(frame);
    api.decoder_destroy(dec);
    api.frame_release(frame);
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.sample_count == 1536 && info.epoch == 15);
    CHECK(info.source_byte_offset == 291 && info.dts.valid && info.dts.ticks == -7 && info.pts.valid);
    CHECK(!info.codec_valid.begin_known && !info.codec_valid.end_known && info.blob_count >= 1);
    ooa_signal_view signal = INIT(ooa_signal_view);
    CHECK(api.frame_signal(frame, 0, &signal) == OOA_OK && signal.samples && signal.sample_count == 1536);
    int positive = 0, negative = 0;
    for (uint32_t i = 0; i < 1536; i++) {
        positive |= signal.samples[i] > 0;
        negative |= signal.samples[i] < 0;
    }
    CHECK(positive && negative);
    ooa_blob_view blob = INIT(ooa_blob_view);
    CHECK(api.frame_blob(frame, 0, &blob) == OOA_OK && blob.source_byte_offset == 291 && blob.bit_count > 0);
    if (supports(OOA_CAP_SCENE_RENDER)) {
        ooa_render_config cfg = INIT(ooa_render_config);
        cfg.epoch = 15;
        cfg.sample_rate = 48000;
        cfg.layout = OOA_5_1;
        ooa_renderer* r = NULL;
        CHECK(api.renderer_create(&cfg, &r) == OOA_OK);
        float storage[6][1536], *planes[6];
        for (int ch = 0; ch < 6; ch++)
            planes[ch] = storage[ch];
        ooa_audio_buffer b = {sizeof(b), 6, 1536, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(r, frame, &b, &result) == OOA_OK && result.output_frames == 1536);
        for (uint32_t ch = 0; ch < 6; ch++) {
            ooa_speaker_view speaker = INIT(ooa_speaker_view);
            CHECK(api.renderer_speaker(r, ch, &speaker) == OOA_OK);
            for (uint32_t i = 0; i < 1536; i++)
                CHECK(storage[ch][i] == (speaker.speaker.role == OOA_CENTRE ? signal.samples[i] : 0));
        }
        api.renderer_destroy(r);
    }
    api.frame_release(frame);
}

static void layout_case(uint32_t preset, uint32_t channels) {
    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.sample_rate = 48000;
    cfg.layout = preset;
    cfg.epoch = 8;
    ooa_renderer* r = NULL;
    CHECK(api.renderer_create(&cfg, &r) == OOA_OK);
    ooa_speaker speakers[10];
    ooa_plane_desc planes[10];
    uint64_t ids[10];
    float samples[10][2];
    for (uint32_t i = 0; i < channels; i++) {
        ooa_speaker_view view = INIT(ooa_speaker_view);
        CHECK(api.renderer_speaker(r, i, &view) == OOA_OK);
        speakers[i] = view.speaker;
        ids[i] = 101 + i;
        samples[i][0] = i + 1;
        samples[i][1] = -samples[i][0];
        planes[i] = (ooa_plane_desc){sizeof(planes[i]), ids[i], samples[i], 1};
    }
    ooa_element_desc bed = INIT(ooa_element_desc);
    bed.kind = OOA_DIRECT_SPEAKERS;
    bed.element_id = 73;
    bed.signal_ids = ids;
    bed.signal_count = channels;
    bed.speakers = (ooa_array){speakers, channels, sizeof(*speakers)};
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.epoch = 8;
    desc.sample_rate = 48000;
    desc.start_sample = -1;
    desc.sample_count = 2;
    desc.planes = (ooa_array){planes, channels, sizeof(*planes)};
    desc.elements = (ooa_array){&bed, 1, sizeof(bed)};
    desc.codec_valid = (ooa_range){1, 1, 1, 2};
    ooa_frame* frame = NULL;
    CHECK(api.frame_create(&desc, &frame) == OOA_OK);
    memset(samples, 0, sizeof(samples));
    memset(ids, 0, sizeof(ids));
    ooa_element_view view = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.signal_count == channels &&
          view.signal_ids[0] == 101);
    float storage[10][4], *outputs[10];
    uint32_t strides[10];
    for (uint32_t i = 0; i < channels; i++) {
        outputs[i] = storage[i];
        strides[i] = 2;
        for (int k = 0; k < 4; k++)
            storage[i][k] = 438;
    }
    ooa_audio_buffer b = {sizeof(b), channels, 1, outputs, strides};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_BUFFER_TOO_SMALL);
    CHECK(result.required_frames == 2 && !result.committed_frames);
    for (uint32_t i = 0; i < channels; i++)
        for (int k = 0; k < 4; k++)
            CHECK(storage[i][k] == 438);
    b.frame_capacity = 2;
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_OK && result.committed_frames == 2);
    CHECK(result.codec_valid.begin_known && result.codec_valid.begin == 1 && result.start_sample == -1);
    for (uint32_t i = 0; i < channels; i++) {
        CHECK(storage[i][0] == i + 1 && storage[i][2] == -(float)(i + 1));
        CHECK(storage[i][1] == 438 && storage[i][3] == 438);
    }
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_INVALID_STATE && result.output_frames == 0);
    CHECK(api.renderer_drain(r, &result) == OOA_END);
    CHECK(api.renderer_reset(r, 8) == OOA_OK);
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_OK);
    api.renderer_destroy(r);
    api.frame_release(frame);
}

static void test_motion(void) {
    const uint64_t id = 918;
    float pcm[4] = {1, -1, 1, 1};
    ooa_plane_desc p = {sizeof(p), id, pcm, 1};
    ooa_motion motion = INIT(ooa_motion);
    motion.kind = OOA_ADM_POLAR;
    motion.begin_sample = 0;
    motion.end_sample = 1;
    motion.first = (ooa_endpoint){{30, 0, 1}, 1};
    motion.last = (ooa_endpoint){{-30, 0, 1}, 1};
    ooa_motion motions[2] = {motion, INIT(ooa_motion)};
    motions[1].kind = OOA_PHYSICAL_LINEAR;
    motions[1].begin_sample = 2;
    motions[1].end_sample = 3;
    motions[1].first = (ooa_endpoint){{0.5, 0.8660254037844386, 0}, 1};
    motions[1].last = (ooa_endpoint){{-0.5, 0.8660254037844386, 0}, 0.5};
    ooa_element_desc obj = INIT(ooa_element_desc);
    obj.kind = OOA_OBJECT;
    obj.element_id = 3;
    obj.signal_ids = &id;
    obj.signal_count = 1;
    obj.motions = ARRAY(motions);
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.sample_rate = 48000;
    desc.sample_count = 4;
    desc.planes = (ooa_array){&p, 1, sizeof(p)};
    desc.elements = (ooa_array){&obj, 1, sizeof(obj)};
    ooa_frame* f = (void*)1;
    desc.required_flags = 3;
    CHECK(api.frame_create(&desc, &f) == OOA_UNSUPPORTED && !f);
    desc.required_flags = 0;
    CHECK(api.frame_create(&desc, &f) == OOA_OK);
    ooa_update_view u = INIT(ooa_update_view);
    CHECK(api.frame_update(f, 0, &u) == OOA_OK && u.element_id == 3 && u.activation == OOA_INITIAL &&
          u.first.position.x == 30);
    CHECK(api.frame_update(f, 1, &u) == OOA_OK && u.kind == OOA_PHYSICAL_LINEAR && u.activation == OOA_UPDATE &&
          u.begin_sample == 2 && u.end_sample == 3 && u.first.position.x == 0.5 && u.last.gain == 0.5);
    if (supports(OOA_CAP_SCENE_RENDER)) {
        ooa_render_config cfg = INIT(ooa_render_config);
        cfg.layout = OOA_STEREO;
        cfg.sample_rate = 48000;
        ooa_renderer* r = NULL;
        CHECK(api.renderer_create(&cfg, &r) == OOA_OK);
        float l[4], rr[4];
        float* planes[] = {l, rr};
        ooa_audio_buffer b = {sizeof(b), 2, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(r, f, &b, &result) == OOA_OK && l[0] > .99f && rr[1] < -.99f);
        CHECK(rr[2] > .99f && l[2] < .001f && l[3] > .499f && l[3] < .501f && rr[3] < .001f);
        CHECK(api.renderer_reset(r, 0) == OOA_OK);
        ooa_frame* bad = NULL;
        motions[0].first.gain = motions[0].last.gain = FLT_MAX;
        pcm[0] = FLT_MAX;
        CHECK(api.frame_create(&desc, &bad) == OOA_OK);
        CHECK(api.renderer_process(r, bad, &b, &result) == OOA_DEPENDENCY_ERROR && !result.output_frames);
        CHECK(api.renderer_process(r, f, &b, &result) == OOA_INVALID_STATE);
        ooa_diagnostic diag = INIT(ooa_diagnostic);
        CHECK(api.renderer_diagnostic(r, &diag) == OOA_OK && diag.status == OOA_DEPENDENCY_ERROR);
        CHECK(api.renderer_reset(r, 0) == OOA_OK && api.renderer_process(r, f, &b, &result) == OOA_OK);
        api.frame_release(bad);
        api.renderer_destroy(r);
    }
    api.frame_release(f);
}

int main(int argc, char** argv) {
    CHECK(argc == 2 && ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    test_prefix();
    test_native_profiles();
    test_decoder(argv[1]);
    test_motion();
    if (supports(OOA_CAP_SCENE_RENDER)) {
        layout_case(OOA_STEREO, 2);
        layout_case(OOA_5_1, 6);
        layout_case(OOA_5_1_2_TOP_SIDE, 8);
        layout_case(OOA_7_1_2_TOP_SIDE, 10);
    }
    api.frame_release(NULL);
    api.frame_retain(NULL);
    api.decoder_destroy(NULL);
    api.renderer_destroy(NULL);
    return 0;
}

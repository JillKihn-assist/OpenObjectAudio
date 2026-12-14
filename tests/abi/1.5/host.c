// SPDX-License-Identifier: Apache-2.0
// Build twice, with the frozen 1.5 header and with the installed SDK header.
#include <ooa/ooa.h>
#include "../../../examples/loaded_library.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define INIT(type) {.struct_size = sizeof(type)}
#define END(field) (offsetof(ooa_api_v1, field) + sizeof(((ooa_api_v1*)0)->field))
#define ABI_15_BYTES END(renderer_add_head_pose)
#ifdef OOA_CURRENT_HEADER
_Static_assert(OOA_ABI_MINOR >= 6 && offsetof(ooa_api_v1, render_plan_create) == ABI_15_BYTES,
               "the first plan entry must follow the 1.5 prefix");
#else
_Static_assert(OOA_ABI_MINOR == 5 && sizeof(ooa_api_v1) == ABI_15_BYTES, "expected the frozen 1.5 table");
#endif

static void negotiate(ooa_api_v1* api, int old_library) {
    // A capacity one byte short of a pointer must preserve all its bytes.
    const size_t capacities[] = {ABI_15_BYTES - 1, ABI_15_BYTES, ABI_15_BYTES + 1};
    for (size_t n = 0; n < sizeof(capacities) / sizeof(*capacities); ++n) {
        unsigned char bytes[ABI_15_BYTES + 16];
        const size_t size = capacities[n];
        const size_t end = size < ABI_15_BYTES ? END(renderer_set_binaural_filters) : ABI_15_BYTES;
        memset(bytes, 0xa5, sizeof(bytes));
        CHECK(ooa_get_api(1, 5, (uint32_t)size, bytes) == OOA_OK);
        ooa_api_v1 prefix = {0};
        memcpy(&prefix, bytes, end);
        CHECK(prefix.struct_size == size && prefix.written_size == end);
        CHECK(old_library ? prefix.required_size == ABI_15_BYTES : prefix.required_size > ABI_15_BYTES);
        CHECK(prefix.renderer_set_binaural_filters && !!prefix.renderer_add_head_pose == (end == ABI_15_BYTES));
        for (size_t i = end; i < sizeof(bytes); ++i) CHECK(bytes[i] == 0xa5);
    }
    if (old_library) {
        memset(api, 0xa5, sizeof(*api));
        CHECK(ooa_get_api(1, 6, sizeof(*api), api) == OOA_ABI_MISMATCH);
        for (size_t i = 0; i < sizeof(*api); ++i) CHECK(((unsigned char*)api)[i] == 0);
    }
    CHECK(ooa_get_api(1, old_library ? 5 : OOA_ABI_MINOR, sizeof(*api), api) == OOA_OK);
    CHECK(api->abi_major == 1 && (old_library ? api->abi_minor == 5 : api->abi_minor >= 6));
    CHECK(api->struct_size == sizeof(*api) && api->written_size == (old_library ? ABI_15_BYTES : sizeof(*api)));
    CHECK(api->renderer_add_head_pose);
#ifdef OOA_CURRENT_HEADER
    if (old_library) {
        CHECK(!api->render_plan_create && !api->render_plan_destroy && !api->renderer_prepare && !api->render_plan_execute);
        ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_OAMD_PREPARE};
        ooa_capability_info cap = INIT(ooa_capability_info);
        CHECK(api->query_capability(&q, &cap) == OOA_UNSUPPORTED);
    } else {
        CHECK(api->render_plan_create && api->render_plan_destroy && api->renderer_prepare && api->render_plan_execute);
    }
#endif
}

// Simulate a host that stores per-plane metadata after each descriptor.
// The second descriptor ends before sample_stride and uses its default of one.
static ooa_frame* make_frame(const ooa_api_v1* api) {
    const float left[] = {0.25f, 0, -0.125f}, right[] = {-0.5f, 0.75f};
    const uint64_t ids[] = {13, 29};
    const struct { ooa_plane_desc plane; uint64_t tag; } planes[] = {
        {{sizeof(ooa_plane_desc), 13, left, 2}, 101},
        {{offsetof(ooa_plane_desc, sample_stride), 29, right, 0}, 102},
    };
    const ooa_speaker speakers[] = {
        {.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_LEFT},
        {.struct_size = sizeof(ooa_speaker), .role = OOA_FRONT_RIGHT},
    };
    ooa_element_desc bed = INIT(ooa_element_desc);
    bed.kind = OOA_DIRECT_SPEAKERS;
    bed.element_id = 7;
    bed.signal_ids = ids;
    bed.signal_count = 2;
    bed.speakers = (ooa_array){speakers, 2, sizeof(*speakers)};
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.sample_rate = 48000;
    desc.sample_count = 2;
    desc.planes = (ooa_array){planes, 2, sizeof(*planes)};
    desc.elements = (ooa_array){&bed, 1, sizeof(bed)};
    ooa_frame* frame = NULL;
    CHECK(api->frame_create(&desc, &frame) == OOA_OK && frame);
    return frame;
}

int main(int argc, char** argv) {
    CHECK(argc == 2 && (!strcmp(argv[1], "1.5") || !strcmp(argv[1], "current")));
    ooa_api_v1 api = {0};
    negotiate(&api, !strcmp(argv[1], "1.5"));
    const char* path = ooa_loaded_library(&api);
    CHECK(path);
    puts(path);

    ooa_frame* frame = make_frame(&api);
    const float pcm[2][2] = {{0.25f, -0.125f}, {-0.5f, 0.75f}};
    for (uint32_t i = 0; i < 2; ++i) {
        ooa_signal_view signal = INIT(ooa_signal_view);
        CHECK(api.frame_signal(frame, i, &signal) == OOA_OK && signal.sample_count == 2);
        CHECK(signal.signal_id == (i ? 29u : 13u) && signal.sample_stride == 1);
        CHECK(signal.samples[0] == pcm[i][0] && signal.samples[1] == pcm[i][1]);
    }
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_SCENE_RENDER};
    ooa_capability_info cap = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &cap) == OOA_OK);
    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.sample_rate = 48000;
    cfg.layout = OOA_STEREO;
    ooa_head_pose pose = {.struct_size = sizeof(pose), .w = 1};
    ooa_renderer* renderer = NULL;
    if (cap.supported) {
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
        CHECK(api.renderer_add_head_pose(renderer, &pose) == OOA_UNSUPPORTED);
        float out[2][2] = {{0}};
        float* channels[] = {out[0], out[1]};
        ooa_audio_buffer buffer = {sizeof(buffer), 2, 2, channels, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.output_frames == 2);
        CHECK(memcmp(out, pcm, sizeof(pcm)) == 0);
        api.renderer_destroy(renderer);
    } else {
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
        CHECK(api.renderer_add_head_pose(NULL, &pose) == OOA_INVALID_ARGUMENT);
    }
    api.frame_release(frame);
    return 0;
}

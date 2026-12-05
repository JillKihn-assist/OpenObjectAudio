// SPDX-License-Identifier: Apache-2.0
// Read an ADM programme and render planar PCM on one worker without an audio device.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _FILE_OFFSET_BITS 64
#endif

#include <ooa/ooa.h>

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#define seek_file _fseeki64
#define tell_file _ftelli64
typedef int64_t file_offset;
#else
#include <sys/types.h>
#define seek_file fseeko
#define tell_file ftello
typedef off_t file_offset;
#endif

#define INIT(type) {.struct_size = sizeof(type)}
enum { block_frames = 1024, max_channels = 10 };

static ooa_api_v1 api;

static ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* dst, uint64_t size) {
    FILE* file = context;
    if (size > SIZE_MAX || seek_file(file, (file_offset)offset, SEEK_SET) != 0)
        return OOA_IO_ERROR;
    return fread(dst, 1, (size_t)size, file) == size ? OOA_OK : OOA_IO_ERROR;
}

static int supported(uint32_t feature) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature};
    ooa_capability_info result = INIT(ooa_capability_info);
    return api.query_capability(&query, &result) == OOA_OK && result.supported;
}

static ooa_status render(ooa_adm_reader* reader, const ooa_render_config* config, uint32_t channels,
                         ooa_adm_diagnostic* diagnostic) {
    ooa_renderer* renderer = NULL;
    ooa_status status = api.renderer_create(config, &renderer);
    if (status != OOA_OK) return status;

    float pcm[max_channels][block_frames], peaks[max_channels] = {0};
    float* planes[max_channels];
    for (uint32_t ch = 0; ch < channels; ++ch) planes[ch] = pcm[ch];
    const ooa_audio_buffer output = {sizeof(output), channels, block_frames, planes, NULL};
    uint64_t frames = 0;
    for (;;) {
        ooa_frame* frame = NULL;
        status = api.adm_reader_read(reader, block_frames, &frame, diagnostic);
        if (status != OOA_OK) break;

        ooa_render_result result = INIT(ooa_render_result);
        status = api.renderer_process(renderer, frame, &output, &result);
        api.frame_release(frame);
        if (status != OOA_OK) break;

        frames += result.output_frames;
        for (uint32_t ch = 0; ch < channels; ++ch)
            for (uint32_t i = 0; i < result.output_frames; ++i) {
                const float sample = planes[ch][i];
                const float magnitude = sample < 0 ? -sample : sample;
                if (magnitude > peaks[ch]) peaks[ch] = magnitude;
            }
    }
    if (status == OOA_END) {
        ooa_render_result result = INIT(ooa_render_result);
        status = api.renderer_drain(renderer, &result);
        if (status == OOA_END) status = OOA_OK;
    }
    for (uint32_t ch = 0; status == OOA_OK && ch < channels; ++ch) {
        ooa_speaker_view speaker = INIT(ooa_speaker_view);
        status = api.renderer_speaker(renderer, ch, &speaker);
        if (status == OOA_OK)
            printf("channel=%" PRIu32 " role=%" PRIu32 " peak=%g\n", ch, speaker.speaker.role, (double)peaks[ch]);
    }
    if (status == OOA_OK) printf("rendered_frames=%" PRIu64 "\n", frames);
    api.renderer_destroy(renderer);
    return status;
}

int main(int argc, char** argv) {
    const struct { const char* name; uint32_t layout, channels; } targets[] = {
        {"stereo", OOA_STEREO, 2}, {"5.1", OOA_5_1, 6},
        {"5.1.2", OOA_5_1_2_TOP_FRONT, 8}, {"7.1.2", OOA_7_1_2_TOP_SIDE, 10},
    };
    const size_t target_count = sizeof(targets) / sizeof(targets[0]);
    size_t target = 0;
    if (argc >= 3)
        while (target < target_count && strcmp(argv[2], targets[target].name) != 0) ++target;
    if (argc < 3 || argc > 4 || target == target_count) {
        fprintf(stderr, "usage: ooa_c_adm_player <input.wav> <stereo|5.1|5.1.2|7.1.2> [programme-id]\n");
        return 2;
    }

    ooa_status status = ooa_get_api(OOA_ABI_MAJOR, 4, sizeof(api), &api);
    if (status != OOA_OK) {
        fprintf(stderr, "ADM playback needs OpenObjectAudio ABI 1.4 (OOA status %d).\n", (int)status);
        return 1;
    }
    if (!supported(OOA_CAP_ADM_READ) || !supported(OOA_CAP_SCENE_RENDER)) {
        fprintf(stderr, "ADM playback needs the ADM reader and scene renderer.\n");
        return 77;
    }

    FILE* file = fopen(argv[1], "rb");
    if (!file) {
        perror(argv[1]);
        return 1;
    }
    const file_offset size = seek_file(file, 0, SEEK_END) == 0 ? tell_file(file) : -1;
    if (size < 0) {
        perror(argv[1]);
        fclose(file);
        return 1;
    }

    const ooa_adm_input input = {.struct_size = sizeof(input), .context = file,
        .read_at = read_at, .byte_count = (uint64_t)size};
    const ooa_adm_config config = {.struct_size = sizeof(config), .programme_id = argc == 4 ? argv[3] : NULL};
    ooa_adm_diagnostic diagnostic = INIT(ooa_adm_diagnostic);
    ooa_adm_reader* reader = NULL;
    ooa_adm_metadata* metadata = NULL;
    ooa_adm_metadata_view view = INIT(ooa_adm_metadata_view);
    status = api.adm_reader_open(&input, &config, &reader, &diagnostic);
    if (status == OOA_OK) status = api.adm_reader_metadata(reader, &metadata);
    if (status == OOA_OK) status = api.adm_metadata_info(metadata, &view);
    if (status == OOA_OK) {
        printf("profile=%s programme=%s sample_rate=%" PRIu32 " readable_frames=%" PRIu64 "\n",
               view.profile, view.selected_programme ? view.selected_programme : "(none)",
               view.sample_rate, view.readable_frames);
        const ooa_render_config render_config = {.struct_size = sizeof(render_config),
            .profile = OOA_SCENE_PROFILE, .sample_rate = view.sample_rate, .epoch = config.epoch,
            .layout = targets[target].layout};
        status = render(reader, &render_config, targets[target].channels, &diagnostic);
    }
    if (status != OOA_OK) {
        fprintf(stderr, "ADM playback failed with OOA status %d", (int)status);
        if (diagnostic.message[0]) fprintf(stderr, ": %s", diagnostic.message);
        fputc('\n', stderr);
    }

    api.adm_metadata_release(metadata);
    api.adm_reader_destroy(reader);
    fclose(file);
    return status == OOA_OK ? 0 : 1;
}

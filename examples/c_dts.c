// SPDX-License-Identifier: Apache-2.0
// Serial worker. Inspect the owned scene before releasing each AU.
#include <ooa/ooa.h>

#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int read_stream(FILE* input, const ooa_api_v1* api, ooa_dts_reader* reader) {
    uint8_t bytes[4096];
    uint32_t size = 0, pos = 0;
    uint64_t packets = 0, frames = 0, samples = 0, heights = 0, fallback = 0;
    uint64_t muted = 0, faded = 0, padding = 0;
    uint64_t explicit_folds = 0, position_folds = 0, component_folds = 0, mixed_folds = 0;
    for (;;) {
        if (pos == size) {
            size = (uint32_t)fread(bytes, 1, sizeof(bytes), input);
            if (ferror(input)) return 1;
            pos = 0;
        }
        ooa_frame* frame = NULL;
        ooa_status status;
        if (size) {
            uint32_t used;
            status = api->dts_push(reader, bytes + pos, size - pos, &used, &frame);
            pos += used; // Keep the suffix. Some of the consumed prefix may be lookahead.
        } else {
            status = api->dts_finish(reader, &frame);
        }
        if (status == OOA_END) break;
        if (status == OOA_NEED_INPUT) continue;
        if (status != OOA_OK) {
            ooa_diagnostic d = {.struct_size = sizeof(d)};
            api->dts_diagnostic(reader, &d);
            fprintf(stderr, "DTS status %d, byte %" PRIu64 ", %s\n", (int)status,
                    d.source_byte_offset, d.message ? d.message : "unknown error");
            return 1;
        }
        ooa_frame_info info = {.struct_size = sizeof(info)};
        ooa_dts_info metadata = {.struct_size = sizeof(metadata)};
        if (api->frame_info(frame, &info) != OOA_OK || api->dts_frame_info(frame, &metadata) != OOA_OK) {
            api->frame_release(frame);
            return 1;
        }
        if (!packets) {
            printf("%u Hz, %u signals, %u elements, %u position updates in first frame\n",
                   info.sample_rate, info.signal_count, info.element_count, info.update_count);
            if (metadata.written_size >= offsetof(ooa_dts_info, exss) + sizeof(metadata.exss) && metadata.exss.present)
                printf("ExSS programme %u, asset %u\n", metadata.exss.presentation, metadata.exss.asset);
            if (api->abi_minor >= 43 && metadata.profile == OOA_DTS_EXSS_MIX &&
                metadata.written_size >= offsetof(ooa_dts_info, exss_asset_mask) + sizeof(metadata.exss_asset_mask))
                printf("Mixed asset mask 0x%x\n", metadata.exss_asset_mask);
            if (api->abi_minor >= 49 &&
                metadata.written_size >= offsetof(ooa_dts_info, exss_mix_lookahead_samples) +
                                         sizeof(metadata.exss_mix_lookahead_samples) &&
                metadata.exss_mix_lookahead_samples)
                printf("Mix filter lookahead %u output samples\n", metadata.exss_mix_lookahead_samples);
            if (api->abi_minor >= 44 && metadata.profile == OOA_DTS_EXSS_MIX &&
                metadata.written_size >= offsetof(ooa_dts_info, exss_drc) + sizeof(metadata.exss_drc))
                printf("Pre-mix DRC requested %u%%, assets 0x%x, Rev2 0x%x, custom 0x%x\n",
                       metadata.exss_drc.requested_percent, metadata.exss_drc.asset_mask,
                       metadata.exss_drc.rev2_mask, metadata.exss_drc.custom_mask);
            if (api->abi_minor >= 45 && metadata.profile == OOA_DTS_EXSS_MIX &&
                metadata.written_size >= offsetof(ooa_dts_info, exss_xll) + sizeof(metadata.exss_xll) &&
                metadata.exss_xll.asset_mask)
                printf("XLL assets 0x%x, compatible Core 0x%x, muted 0x%x, fading in 0x%x\n",
                       metadata.exss_xll.asset_mask, metadata.exss_xll.core_mask,
                       metadata.exss_xll.muted_mask, metadata.exss_xll.fade_in_mask);
            if (metadata.profile == OOA_DTS_UHD_ACE) {
                ooa_dts_ace_info ace = {.struct_size = sizeof(ace)};
                if (api->dts_ace_frame_info(frame, &ace) != OOA_OK) {
                    api->frame_release(frame);
                    return 1;
                }
                printf("ACE lookahead %u samples, known coded channels 0x%x, %s\n",
                       ace.lookahead_samples, ace.coded_known_mask,
                       info.scene_bound ? "speaker bed" : "partial binding, coded PCM only");
            }
            if (metadata.written_size >= offsetof(ooa_dts_info, hd_position_mask) + sizeof(metadata.hd_position_mask)
                && metadata.hd_declarations)
                printf("First AU has %u HD declarations, %u points, position mask 0x%x\n",
                       metadata.hd_declarations, info.update_count, metadata.hd_position_mask);
        }
        ++frames;
        const unsigned span = api->abi_minor >= 46 &&
            metadata.written_size >= offsetof(ooa_dts_info, exss_core_aus) + sizeof(metadata.exss_core_aus)
            ? metadata.exss_core_aus : 0;
        packets += span ? span : 1;
        samples += info.sample_count;
        if (metadata.written_size >= offsetof(ooa_dts_info, core_padding_samples) + sizeof(metadata.core_padding_samples))
            padding += metadata.core_padding_samples;
        heights += metadata.standard_heights;
        fallback += metadata.compatibility_fallback;
        if (metadata.written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(metadata.hd_au_flags)) {
            muted += (metadata.hd_au_flags & OOA_DTS_HD_XLL_MUTED) != 0;
            faded += (metadata.hd_au_flags & OOA_DTS_HD_XLL_FADE_IN) != 0;
        }
        if (metadata.written_size >= offsetof(ooa_dts_info, hd_fold) + sizeof(metadata.hd_fold)) {
            explicit_folds += metadata.hd_fold == OOA_DTS_FOLD_EXPLICIT;
            position_folds += metadata.hd_fold == OOA_DTS_FOLD_POSITION;
            component_folds += metadata.hd_fold == OOA_DTS_FOLD_COMPONENTS;
            mixed_folds += metadata.hd_fold == OOA_DTS_FOLD_MIXED;
        }
        api->frame_release(frame);
    }
    if (!packets) return 1;
    if (frames != packets) printf("%" PRIu64 " decoded frames\n", frames);
    printf("%" PRIu64 " AUs, %" PRIu64 " samples, %" PRIu64 " overhead AUs, %" PRIu64 " fallback %s\n",
           packets, samples, heights, fallback, frames == packets ? "AUs" : "frames");
    if (muted || faded)
        printf("XLL: %" PRIu64 " muted AUs, %" PRIu64 " fade-in AUs\n", muted, faded);
    if (padding) printf("Core alignment: %" PRIu64 " samples included\n", padding);
    if (explicit_folds || position_folds || component_folds || mixed_folds)
        printf("HD object folds: %" PRIu64 " explicit AUs, %" PRIu64 " approximate position AUs, "
               "%" PRIu64 " component AUs, %" PRIu64 " mixed AUs\n",
               explicit_folds, position_folds, component_folds, mixed_folds);
    return 0;
}

int main(int argc, char** argv) {
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = OOA_BYTE_STREAM};
    if (argc == 3 && !strcmp(argv[2], "objects")) cfg.presentation = OOA_DTS_UHD_OBJECTS;
    else if (argc == 3 && !strcmp(argv[2], "ace")) cfg.presentation = OOA_DTS_NATIVE_ACE_V1;
    else if (argc == 3 && !strcmp(argv[2], "bed")) cfg.presentation = OOA_DTS_COMPATIBILITY_BED;
    else if (argc == 3 && !strcmp(argv[2], "mode1")) cfg.presentation = OOA_DTS_HD_MODE1_V1;
    else if (argc == 3 && !strcmp(argv[2], "hd-objects")) cfg.presentation = OOA_DTS_HD_OBJECTS_V1;
    else if (argc != 2) {
        static const struct { const char* name; uint32_t mode; } modes[] = {
            {"mix", OOA_DTS_NATIVE_EXSS_MIX_V1},
            {"core", OOA_DTS_NATIVE_CORE_V1}, {"mono-a", OOA_DTS_NATIVE_MONO_A_V1},
            {"mono-b", OOA_DTS_NATIVE_MONO_B_V1}, {"xll", OOA_DTS_NATIVE_XLL_V1},
            {"express", OOA_DTS_NATIVE_EXPRESS_V1}, {"express-stereo", OOA_DTS_NATIVE_EXPRESS_STEREO_V1}
        };
        for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i)
            if (argc >= 3 && !strcmp(argv[2], modes[i].name)) cfg.presentation = modes[i].mode;
        const int mix = cfg.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1;
        if (!cfg.presentation || (mix ? (argc < 4 || argc > 5) : argc > 4)) {
            fprintf(stderr, "Usage: ooa_c_dts INPUT [bed|objects|ace|mode1|hd-objects|mix N [PERCENT]|(core|mono-a|mono-b|xll|express|express-stereo) [N]]\n");
            return 2;
        }
        if (argc >= 4) {
            if (argv[3][0] < '0' || argv[3][0] > '7' || argv[3][1]) {
                fprintf(stderr, "Expected an ExSS programme index from 0 to 7\n");
                return 2;
            }
            const uint32_t id = (uint32_t)(argv[3][0] - '0');
            if (cfg.presentation == OOA_DTS_NATIVE_EXPRESS_V1 || cfg.presentation == OOA_DTS_NATIVE_EXPRESS_STEREO_V1) {
                cfg.required_flags = OOA_DTS_SELECT_EXPRESS_PRESENTATION;
                cfg.express_presentation = id;
            } else {
                cfg.required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION;
                cfg.exss_presentation = id;
            }
        }
        if (argc == 5) {
            uint32_t percent = 0;
            const char* text = argv[4];
            if (!*text) return 2;
            for (; *text; ++text) {
                if (*text < '0' || *text > '9') return 2;
                percent = percent * 10 + (uint32_t)(*text - '0');
                if (percent > 100) return 2;
            }
            cfg.required_flags |= OOA_DTS_EXSS_MIX_DRC_PERCENT;
            cfg.exss_mix_drc_percent = percent;
        }
    }
    ooa_api_v1 api = {0};
    if (ooa_get_api(1, 8, sizeof(api), &api) != OOA_OK ||
        api.written_size < offsetof(ooa_api_v1, dts_frame_info) + sizeof(api.dts_frame_info)) {
        fprintf(stderr, "Requires libooa ABI 1.8\n");
        return 1;
    }
    if ((cfg.required_flags & OOA_DTS_EXSS_MIX_DRC_PERCENT) && api.abi_minor < 44) {
        fprintf(stderr, "Pre-mix DRC levels require libooa ABI 1.44\n");
        return 1;
    }
    if (cfg.required_flags == OOA_DTS_SELECT_EXSS_PRESENTATION && api.abi_minor < 42) {
        fprintf(stderr, "ExSS programme selection for Core and XLL requires libooa ABI 1.42\n");
        return 1;
    }
    if (cfg.presentation == OOA_DTS_NATIVE_CORE_V1 || cfg.presentation == OOA_DTS_NATIVE_MONO_A_V1 ||
        cfg.presentation == OOA_DTS_NATIVE_MONO_B_V1 || cfg.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1) {
        const uint32_t minor = cfg.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1 ? 43 :
                               cfg.presentation == OOA_DTS_NATIVE_CORE_V1 ? 17 : 41;
        ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
                                  .required_flags = OOA_DTS_NATIVE_CORE};
        ooa_capability_info cap = {.struct_size = sizeof(cap)};
        if (api.abi_minor < minor || api.query_capability(&q, &cap) != OOA_OK || !cap.supported) {
            fprintf(stderr, "Requires libooa ABI 1.%u with native DTS Core\n", minor);
            return 1;
        }
        if (cfg.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1 && api.abi_minor >= 49)
            cfg.required_flags |= OOA_DTS_EXSS_MIX_RESAMPLE;
    }
    if (cfg.presentation == OOA_DTS_NATIVE_EXPRESS_V1 || cfg.presentation == OOA_DTS_NATIVE_EXPRESS_STEREO_V1 ||
        cfg.presentation == OOA_DTS_NATIVE_XLL_V1) {
        const int xll = cfg.presentation == OOA_DTS_NATIVE_XLL_V1;
        const uint32_t minor = cfg.presentation == OOA_DTS_NATIVE_EXPRESS_STEREO_V1 ? 40 :
                               xll ? 25 : cfg.required_flags ? 24 : 21;
        ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
                                  .required_flags = xll ? OOA_DTS_NATIVE_XLL :
                                      cfg.required_flags ? cfg.required_flags : OOA_DTS_NATIVE_EXPRESS};
        ooa_capability_info cap = {.struct_size = sizeof(cap)};
        if (api.abi_minor < minor || api.query_capability(&q, &cap) != OOA_OK || !cap.supported) {
            fprintf(stderr, "Requires libooa ABI 1.%u with %s\n", minor, xll ? "standalone XLL" : "native DTS Express");
            return 1;
        }
    }
    if (cfg.presentation == OOA_DTS_NATIVE_ACE_V1) {
        ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
                                  .required_flags = OOA_DTS_NATIVE_ACE};
        ooa_capability_info cap = {.struct_size = sizeof(cap)};
        if (api.abi_minor < 23 ||
            api.written_size < offsetof(ooa_api_v1, dts_ace_frame_info) + sizeof(api.dts_ace_frame_info) ||
            api.query_capability(&q, &cap) != OOA_OK || !cap.supported) {
            fprintf(stderr, "Requires libooa ABI 1.23 with native DTS-UHD ACE\n");
            return 1;
        }
    }
    if (cfg.presentation == OOA_DTS_HD_MODE1_V1 || cfg.presentation == OOA_DTS_HD_OBJECTS_V1) {
        const int mode1 = cfg.presentation == OOA_DTS_HD_MODE1_V1;
        const uint32_t minor = mode1 ? 13 : 14;
        ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_DTS_DECODE,
                                  .required_flags = mode1 ? OOA_DTS_MODE1_SCENE : OOA_DTS_HD_OBJECT_SCENE};
        ooa_capability_info cap = {.struct_size = sizeof(cap)};
        if (api.abi_minor < minor || api.query_capability(&q, &cap) != OOA_OK || !cap.supported) {
            fprintf(stderr, "Requires libooa ABI 1.%u with DTS-HD %s v1\n", minor, mode1 ? "Mode 1" : "objects");
            return 1;
        }
        if (!mode1 && api.abi_minor >= 15) {
            q.required_flags = OOA_DTS_HD_EXPANDED_SOURCES;
            if (api.query_capability(&q, &cap) == OOA_OK && cap.supported)
                cfg.required_flags = OOA_DTS_HD_EXPANDED_SOURCES;
        }
    }
    ooa_dts_reader* reader = NULL;
    if (api.dts_create(&cfg, &reader) != OOA_OK) {
        fprintf(stderr, "Cannot create the selected DTS reader\n");
        return 1;
    }
    FILE* input = fopen(argv[1], "rb");
    int result = 1;
    if (input) {
        result = read_stream(input, &api, reader);
        fclose(input);
    } else perror(argv[1]);
    api.dts_destroy(reader);
    return result;
}

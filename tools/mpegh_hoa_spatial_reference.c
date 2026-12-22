// SPDX-License-Identifier: Apache-2.0
// Offline driver for the HOA spatial layer of a local libmpegh f7ff0ac checkout.
//
// It is compiled by tools/verify_mpegh_hoa_prediction.py against the
// checkout's own headers and static library. No libmpegh source or table is
// part of this repository. The driver reads HOAConfig, per-AU HOAFrame bits
// and core-decoder transport PCM from stdin and writes ACN/N3D coefficients,
// or renders given coefficients with the libmpegh HOA renderer.
//
// stdin, little endian:
//   "OOAH", u32 mode, u32 transports, u32 frames, u32 config bytes, config
//   per AU: u32 frame bytes, frame bytes, f32 [transports][1024]
//   mode 0  reuse the frame structure as libmpegh's decoder does
//   mode 1  clear ps_prediction_active before each HOAFrame is parsed
//   mode 2  render: config as above, per AU f32 [coefficients][1024] (no frame bytes)
// stdout: per AU f32 [coefficients or speakers][1024]
// stderr: one JSON line per AU with the prediction state that synthesis used.
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <impeghd_type_def.h>
#include "impd_drc_common.h"
#include "impd_drc_extr_delta_coded_info.h"
#include "impd_drc_struct.h"
#include "impeghd_hoa_common_values.h"
#include "impeghd_hoa_data_types.h"
#include "impeghd_error_codes.h"
#include "impeghd_hoa_nfc_filtering.h"
#include "ia_core_coder_bitbuffer.h"
#include "ia_core_coder_cnst.h"
#include "impeghd_hoa_matrix_struct.h"
#include "impeghd_hoa_matrix.h"
#include "ia_core_coder_config.h"
#include "impeghd_hoa_space_positions.h"
#include "impeghd_hoa_simple_mtrx.h"
#include "impeghd_hoa_render_mtrx.h"
#include "impeghd_hoa_config.h"
#include "impeghd_hoa_renderer.h"
#include "impeghd_hoa_dec_struct.h"
#include "impeghd_hoa_frame.h"
#include "impeghd_hoa_frame_params.h"
#include "impeghd_hoa_spatial_decoder_struct.h"
#include "impeghd_hoa_spatial_decoder.h"

enum { FRAME = 1024, SCRATCH = 64 << 20, RENDER_LAYOUT = 19 };

static void fail(const char *what, long code) {
    fprintf(stderr, "error: %s (%ld)\n", what, code);
    exit(1);
}

static void take(void *data, size_t size) {
    if (size && fread(data, 1, size, stdin) != size) fail("truncated input", (long)size);
}

static UWORD32 word(void) {
    unsigned char b[4];
    take(b, 4);
    return (UWORD32)b[0] | (UWORD32)b[1] << 8 | (UWORD32)b[2] << 16 | (UWORD32)b[3] << 24;
}

static UWORD8 *bytes(UWORD32 *size) {
    *size = word();
    // The authored fixtures encode the metadata length in a single byte.
    if (!*size || *size > 255) fail("invalid metadata size", *size);
    // libmpegh's reader may look a few bytes ahead of the last whole word.
    UWORD8 *data = calloc(*size + 16, 1);
    if (!data) fail("out of memory", 0);
    take(data, *size);
    return data;
}

static void put(const FLOAT32 *data, size_t count) {
    if (fwrite(data, sizeof *data, count, stdout) != count) fail("short write", (long)count);
}

static void state(UWORD32 au, const ia_hoa_frame_struct *frame, const ia_hoa_config_struct *config,
                  const ia_hoa_dec_frame_param_str *param) {
    UWORD32 L = config->num_coeffs, K = config->pred_dir_sigs;
    fprintf(stderr, "{\"au\":%u,\"independent\":%d,\"directions\":%d,\"vectors\":%u,"
            "\"ps_prediction_active\":%d,\"targets\":[", au, frame->hoa_independency_flag,
            frame->num_of_dir_sigs, frame->num_of_vec_sigs, frame->ps_prediction_active);
    const char *comma = "";
    for (UWORD32 k = 0; k < L; ++k) {
        if (!param->prediction_type_vec[k]) continue;
        fprintf(stderr, "%s{\"node\":%u,\"sources\":[", comma, k);
        for (UWORD32 j = 0; j < K; ++j)
            fprintf(stderr, "%s[%u,%d]", j ? "," : "", param->prediction_indices_mat[j*L + k],
                    param->quant_pred_fact_mat[j*L + k]);
        fprintf(stderr, "]}");
        comma = ",";
    }
    fprintf(stderr, "],\"dir_channels\":[");
    for (int i = 0; i < frame->num_of_dir_sigs; ++i)
        fprintf(stderr, "%s%d", i ? "," : "", frame->dir_sig_channel_ids[i]);
    fprintf(stderr, "]}\n");
}

static void render(ia_hoa_config_struct *config, UWORD32 frames, void *scratch) {
    static ia_render_hoa_str renderer;
    static ia_speaker_config_3d layout;
    layout.spk_layout_type = 0;
    layout.cicp_spk_layout_idx = RENDER_LAYOUT;
    WORD32 order = (WORD32)config->order;
    IA_ERRORCODE err = impeghd_hoa_ren_renderer_init(&renderer, RENDER_LAYOUT, &layout, &order, 1, 1, scratch);
    if (err) fail("renderer init", err);
    err = impeghd_hoa_ren_input_init(&renderer, &layout, order, config, 0, 0.f, 48000, 13);
    if (err) fail("renderer input init", err);
    UWORD32 L = config->num_coeffs, S = (UWORD32)renderer.num_out_channels;
    FLOAT32 *in = malloc(sizeof *in * L * FRAME), *out = malloc(sizeof *out * S * FRAME);
    if (!in || !out) fail("out of memory", 0);
    fprintf(stderr, "{\"speakers\":%u,\"layout\":%d}\n", S, RENDER_LAYOUT);
    for (UWORD32 au = 0; au < frames; ++au) {
        take(in, sizeof *in * L * FRAME);
        err = impeghd_hoa_ren_block_process(&renderer, in, (WORD32)L, FRAME, 0, scratch, out);
        if (err) fail("render", err);
        put(out, (size_t)S * FRAME);
    }
    free(in);
    free(out);
}

int main(void) {
    char magic[4];
    take(magic, 4);
    if (memcmp(magic, "OOAH", 4)) fail("bad magic", 0);
    UWORD32 mode = word(), transports = word(), frames = word(), size;
    if (mode > 2 || !transports || transports > HOA_MAX_ADDITIONAL_CODERS) fail("bad header", mode);

    static ia_hoa_config_struct config;
    static ia_hoa_frame_struct frame;
    static ia_spatial_dec_str spatial;
    static ia_bit_buf_struct bits;
    void *scratch = calloc(SCRATCH, 1);
    if (!scratch) fail("out of memory", 0);

    jmp_buf underflow;
    if (setjmp(underflow)) fail("truncated HOA bits", bits.cnt_bits);
    bits.xmpeghd_jmp_buf = &underflow;
    UWORD8 *data = bytes(&size);
    config.num_transport_ch = transports;
    config.core_coder_frame_length = FRAME;
    ia_core_coder_create_init_bit_buf(&bits, data, size);
    IA_ERRORCODE err = impeghd_fill_config(&bits, &config);
    if (err) fail("HOAConfig", err);
    free(data);
    if (mode == 2) {
        render(&config, frames, scratch);
        free(scratch);
        return 0;
    }
    frame.ptr_config_data = &config;
    err = impeghd_hoa_spatial_init(&spatial, &config, scratch);
    if (err) fail("spatial init", err);

    UWORD32 L = config.num_coeffs;
    FLOAT32 *pcm = malloc(sizeof *pcm * transports * FRAME), *out = calloc((size_t)L * FRAME, sizeof *out);
    if (!pcm || !out) fail("out of memory", 0);
    for (UWORD32 au = 0; au < frames; ++au) {
        data = bytes(&size);
        take(pcm, sizeof *pcm * transports * FRAME);
        if (mode == 1) frame.ps_prediction_active = 0;
        ia_core_coder_create_init_bit_buf(&bits, data, size);
        err = impeghd_hoa_frame(&bits, &frame);
        if (err) fail("HOAFrame", err);
        err = impeghd_hoa_spatial_process(&spatial, pcm, out, scratch, &frame);
        if (err) fail("spatial process", err);
        state(au, &frame, &config, &spatial.frame_params_handle);
        put(out, (size_t)L * FRAME);
        free(data);
    }
    free(pcm);
    free(out);
    free(scratch);
    return 0;
}

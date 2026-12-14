/* SPDX-License-Identifier: Apache-2.0 */
/* C declarations of the Rust shim in src/lib.rs over the pinned truehd crate.
 * Private to OpenObjectAudio's TrueHD adapter; not an installed interface. */
#ifndef OOA_TRUEHD_SHIM_H
#define OOA_TRUEHD_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OOA_TRUEHD_OK = 0,
    OOA_TRUEHD_NEED_INPUT = 1,
    OOA_TRUEHD_INVALID_ARGUMENT = -1,
    OOA_TRUEHD_CORRUPT = -2,
    OOA_TRUEHD_TRUNCATED = -3,
    OOA_TRUEHD_FAILED = -4,
    OOA_TRUEHD_FINISHED = -5,
    OOA_TRUEHD_PANIC = -6
};

typedef struct OoaTrueHd OoaTrueHd;

typedef struct OoaTrueHdSixteenChannel {
    uint8_t present;
    uint8_t dyn_object_only;
    uint8_t lfe_present;
    uint8_t lfe_only;
    uint8_t content_description;
    uint8_t isf;
    uint8_t dynamic_object_count;
    uint8_t channel_count;
    uint16_t channel_assignment;
    uint16_t reserved;
} OoaTrueHdSixteenChannel;

typedef struct OoaTrueHdFrameInfo {
    uint64_t frame_index;
    uint64_t byte_offset;
    uint64_t epoch;
    uint64_t start_sample;
    uint32_t sample_rate;
    uint32_t sample_count;
    uint32_t channel_count;
    uint32_t presentation;
    uint32_t gap_before;
    uint32_t oamd_count;
    uint32_t label_count;
    uint8_t major_sync;
    uint8_t is_duplicate;
    uint8_t configuration_changed;
    uint8_t two_channel_modifier;
    const int32_t* pcm;
    const uint8_t* labels;
    OoaTrueHdSixteenChannel sixteen_channel;
} OoaTrueHdFrameInfo;

typedef struct OoaTrueHdOamd {
    const uint8_t* bytes;
    size_t size;
    uint8_t has_sample_offset;
    uint8_t has_duration;
    uint8_t crate_parsed;
    uint8_t reserved;
    uint32_t sample_offset;
    uint32_t duration;
    uint32_t object_count;
    uint32_t bed_objects;
    uint32_t isf_objects;
    uint32_t dynamic_objects;
    uint32_t block_count;
    uint32_t md_sample_offset;
    const double* positions;
    const int8_t* gains;
    const uint8_t* inactive;
    const uint8_t* bed_or_isf;
    const uint32_t* block_offset_factors;
    const uint32_t* ramp_durations;
} OoaTrueHdOamd;

OoaTrueHd* ooa_truehd_create(uint32_t presentation, uint8_t strict);
void ooa_truehd_destroy(OoaTrueHd* decoder);
int32_t ooa_truehd_push(OoaTrueHd* decoder, const uint8_t* data, size_t size);
int32_t ooa_truehd_finish(OoaTrueHd* decoder);
void ooa_truehd_reset(OoaTrueHd* decoder);
int32_t ooa_truehd_next(OoaTrueHd* decoder, OoaTrueHdFrameInfo* info);
int32_t ooa_truehd_oamd(const OoaTrueHd* decoder, uint32_t index, OoaTrueHdOamd* out);
size_t ooa_truehd_error(const OoaTrueHd* decoder, char* buffer, size_t capacity);

#ifdef __cplusplus
}
#endif

#endif

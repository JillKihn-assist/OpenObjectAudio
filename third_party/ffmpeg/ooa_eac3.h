/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef OOA_FFMPEG_EAC3_H
#define OOA_FFMPEG_EAC3_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct AVCodecContext;

typedef struct OOAEC3HeaderV1 {
    int stream_type;
    int substream_id;
    int acmod;
    int lfe_on;
    int sample_rate;
    int num_blocks;
    int channel_map_present;
    uint16_t channel_map; /* Effective Table E.1.4 locations, including acmod/lfeon defaults. */
    int parser_detail;    /* Original syntax parser status, zero otherwise. */
} OOAEC3HeaderV1;

/* Inspect one complete big-endian AC-3 or E-AC-3 syncframe without padding.
 * Independent and dependent IDs retain their source identity. AC-3 returns
 * OOA_AC3_CORE with implicit ID 0. Converted E-AC-3 requires ID 0.
 * On failure only parser_detail is available. */
int ooa_eac3_parse_header_v1(const uint8_t *syncframe, int size, OOAEC3HeaderV1 *out);

enum { OOA_AC3_CORE = 3 }; /* Observer identity for an AC-3 syncframe (implicit ID 0). */
enum { OOA_EAC3_SKIP, OOA_EAC3_AUX };
enum { OOA_EAC3_BIG_ENDIAN, OOA_EAC3_WORD_SWAPPED };

typedef struct OOAEC3RegionV1 {
    const uint8_t *syncframe; /* Normalized, most significant bit first. */
    int syncframe_size;       /* Bytes. */
    int packet_byte_offset;   /* Relative to the submitted AVPacket.data. */
    int stream_type;          /* E-AC-3 strmtyp 0..2, or OOA_AC3_CORE. */
    int substream_id;
    int kind;                 /* Skip field or declared auxiliary user bits. */
    int block_index;          /* Zero based, -1 for auxiliary data. */
    int bit_offset;           /* Relative to the normalized syncframe. */
    int bit_count;
    int byte_order;           /* Source byte order before normalization. */
} OOAEC3RegionV1;

/* Both region and syncframe are borrowed for this synchronous call. Return zero
 * to continue, any other value to abort decoding with AVERROR_EXTERNAL. The
 * caller commits candidates after successful decoding of the entire packet.
 * Recreate the decoder after a failed transaction to discard codec history. */
typedef int (*OOAEC3ObserverV1)(void *opaque, const OOAEC3RegionV1 *region);

/* Install on an open float E-AC-3 decoder, before packet submission. Serialize
 * with codec operations. A null observer detaches. Flush preserves registration.
 * Each packet starts on a syncframe boundary and uses one byte order throughout.
 * Normalize individually stored syncframes before packing a mixed-order source.
 * byte_order describes the submitted packet. The caller selects one independent
 * programme for the lifetime of the context and submits its original syncframes.
 * Each independent may be followed by up to eight consecutive dependents
 * starting at ID 0. Each encoded source retains its own synthesis history. */
int ooa_eac3_set_observer_v1(struct AVCodecContext *ctx,
                             OOAEC3ObserverV1 observer, void *opaque);

#ifdef __cplusplus
}
#endif
#endif

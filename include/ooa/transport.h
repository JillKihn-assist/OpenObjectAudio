// SPDX-License-Identifier: Apache-2.0
#ifndef OOA_TRANSPORT_H
#define OOA_TRANSPORT_H

#include <stdint.h>

#if defined(_WIN32)
#define OOA_TRANSPORT_CALL __cdecl
#if defined(OOA_TRANSPORT_BUILD_SHARED)
#define OOA_TRANSPORT_PUBLIC __declspec(dllexport)
#else
#define OOA_TRANSPORT_PUBLIC __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define OOA_TRANSPORT_CALL
#define OOA_TRANSPORT_PUBLIC __attribute__((visibility("default")))
#else
#define OOA_TRANSPORT_CALL
#define OOA_TRANSPORT_PUBLIC
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OOA_TRANSPORT_ABI_MAJOR 1u
#define OOA_TRANSPORT_ABI_MINOR 0u

typedef int32_t ooa_transport_status;
enum {
    OOA_TRANSPORT_OK = 0,
    OOA_TRANSPORT_INVALID_ARGUMENT = -1,
    OOA_TRANSPORT_INVALID_STATE = -2,
    OOA_TRANSPORT_REJECTED = -3,
    OOA_TRANSPORT_ABI_MISMATCH = -4,
    OOA_TRANSPORT_OUT_OF_MEMORY = -5,
    OOA_TRANSPORT_INTERNAL_ERROR = -6
};

enum {
    OOA_TRANSPORT_AC3 = 1,    /* One AC-3 frame or one six-block E-AC-3 AU. */
    OOA_TRANSPORT_DTS_CORE,   /* One normal DTS core frame. */
    OOA_TRANSPORT_DTS_HD,     /* 48 kHz BE16 core, alignment and one ExSS 0. */
    OOA_TRANSPORT_TRUEHD_MAT  /* One FBA AU per push, starting at a major sync. */
};

typedef struct ooa_transport ooa_transport;

/* One complete IEC 61937 repetition period of interleaved little-endian
   16-bit carrier words. Treat bytes as compressed data, never as PCM. */
typedef struct {
    const uint8_t* bytes;
    uint32_t byte_count, carrier_rate_hz;
    uint16_t carrier_channels, carrier_frames;
    uint16_t pc, pd; /* Raw burst-info and type-specific length-code. */
} ooa_transport_burst;

/* Fixed ABI 1 layout. The caller owns this descriptor. Pointers borrow the
   handle until its next push, finish, reset or destroy. Consume all bursts
   in array order. REJECTED supplies a NUL-terminated diagnostic and the
   failing frame or boundary offset in bytes since creation or reset. */
typedef struct {
    ooa_transport_burst bursts[2];
    uint32_t burst_count;
    const char* error;
    uint64_t error_offset;
} ooa_transport_result;

/* Serial worker-thread API. Packing can allocate. No devices are opened.
   push borrows exactly one complete AU for this call. OK consumes it even
   when burst_count is zero. finish flushes in one call and is idempotent
   on success. Carrier rate and E-AC-3 blocks per syncframe remain fixed
   until reset. Reset after stream failure or before starting another stream. */
typedef struct {
    uint32_t written_size, abi_major, abi_minor;
    ooa_transport_status(OOA_TRANSPORT_CALL* create)(uint32_t format, ooa_transport** out);
    ooa_transport_status(OOA_TRANSPORT_CALL* push)(ooa_transport*, const uint8_t* au,
                                                  uint32_t byte_count, ooa_transport_result*);
    ooa_transport_status(OOA_TRANSPORT_CALL* finish)(ooa_transport*, ooa_transport_result*);
    ooa_transport_status(OOA_TRANSPORT_CALL* reset)(ooa_transport*);
    void(OOA_TRANSPORT_CALL* destroy)(ooa_transport*);
} ooa_transport_api_v1;

/* Request the complete 1.0 table or a larger compatible table. On failure
   out_table is untouched. Release handles before unloading this library. */
OOA_TRANSPORT_PUBLIC ooa_transport_status OOA_TRANSPORT_CALL
ooa_transport_get_api(uint32_t required_major, uint32_t minimum_minor, uint32_t table_size, void* out_table);

#ifdef __cplusplus
}
#endif
#endif

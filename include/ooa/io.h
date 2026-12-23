// SPDX-License-Identifier: Apache-2.0
#ifndef OOA_IO_H
#define OOA_IO_H
#include <ooa/ooa.h>

#if defined(_WIN32)
#if defined(OOA_IO_BUILD_SHARED)
#define OOA_IO_PUBLIC __declspec(dllexport)
#else
#define OOA_IO_PUBLIC __declspec(dllimport)
#endif
#elif defined(__GNUC__)
#define OOA_IO_PUBLIC __attribute__((visibility("default")))
#else
#define OOA_IO_PUBLIC
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define OOA_IO_ABI_MAJOR 1u
#define OOA_IO_ABI_MINOR 1u
#define OOA_IO_AUTO_STREAM UINT32_MAX
#define OOA_IO_ALL_FRAMES UINT64_MAX
#define OOA_IO_CANCELLED (-1000)

typedef struct ooa_pcm_cursor ooa_pcm_cursor;
typedef ooa_status (OOA_CALL *ooa_io_core)(uint32_t, uint32_t, uint32_t, void*);
typedef uint32_t (OOA_CALL *ooa_io_cancel)(void* user);

/* Zero structures, set struct_size. All paths and strings are UTF-8. Keep
   both modules loaded through close(). Keep the source file unchanged.
   No call may re-enter the same cursor. */
typedef struct {
    uint32_t struct_size, written_size, required_size;
    uint32_t offset_known;
    uint64_t source_byte_offset;
    char operation[64], message[384];
    uint32_t core_known, core_stage; /* OOA_STAGE_* when supplied by the core */
    int32_t detail;
    uint32_t bit_known;
    uint64_t source_bit_offset;
} ooa_io_error;

typedef struct {
    uint32_t struct_size, index, sample_rate, channels, is_default;
    const char *codec, *language, *title;
} ooa_io_stream;

typedef struct {
    uint32_t struct_size, stream, programme, sample_rate, dependents;
} ooa_io_programme;

/* The probe callbacks borrow each record only until they return. Audio
   stream indices count every container stream. Zero rates and channel
   counts are unknown. Return OOA_OK to continue or an error to abort. */
typedef ooa_status (OOA_CALL *ooa_io_stream_fn)(void*, const ooa_io_stream*);
typedef ooa_status (OOA_CALL *ooa_io_programme_fn)(void*, const ooa_io_programme*);
typedef struct {
    uint32_t struct_size, stream, programme_known, programme;
    void* user;
    ooa_io_stream_fn on_stream;
    ooa_io_programme_fn on_programme;
} ooa_io_probe_config;

typedef struct {
    uint32_t struct_size, stream, programme, layout; /* TrueHD: 0 (auto) or OOA_TRUEHD_FOURTH */
    /* ABI 1.1. Optional caller-selected local TrueHD index, borrowed for
       the duration of open or render_file. NULL keeps it in memory. */
    const char* index_path;
} ooa_io_config;

typedef struct {
    uint32_t struct_size, written_size, required_size;
    uint32_t stream, programme, layout, sample_rate, channels, frame_count_known;
    uint64_t frame_count;
    ooa_speaker speakers[16]; /* OOA_BINAURAL: left and right ear, roles OOA_FRONT_LEFT/RIGHT */
} ooa_io_info;

typedef struct {
    uint32_t struct_size, written_size, required_size;
    uint32_t frames;
    uint64_t start_sample;
} ooa_io_block;

/* TrueHD file index and decoder costs. Counts measure elementary bytes,
   not container headers or physical device I/O. Preroll counts skipped PCM. */
typedef struct {
    uint32_t struct_size, written_size, required_size, index_reused;
    uint64_t scan_bytes, read_bytes, preroll_frames, checkpoints;
} ooa_io_stats;

typedef struct {
    uint32_t abi_major, abi_minor, written_size;
    /* Local files. probe enumerates audio streams, then optionally the first
       complete E-AC-3 AU. TrueHD has no E-AC-3 programme records.
       Passing a null error sink is valid. */
    ooa_status (OOA_CALL *probe)(ooa_io_core, const char* path, const ooa_io_probe_config*, ooa_io_error*);
    ooa_status (OOA_CALL *open)(ooa_io_core, const char* path, const ooa_io_config*, ooa_pcm_cursor**,
                                ooa_io_info*, ooa_io_error*);
    /* Worker-serial. At most frame_capacity frames in the caller's buffer.
       OOA_OK returns a nonempty block. OOA_END means clean, drained EOF.
       Decode failures persist until a successful seek or close. */
    ooa_status (OOA_CALL *read)(ooa_pcm_cursor*, const ooa_audio_buffer*, ooa_io_block*, ooa_io_error*);
    /* Zero-based audible PCM frames. On success the next read starts here.
       A failed seek leaves the previous playback state intact. */
    ooa_status (OOA_CALL *seek)(ooa_pcm_cursor*, uint64_t sample, ooa_io_cancel, void* user, ooa_io_error*);
    void (OOA_CALL *close)(ooa_pcm_cursor*);
    /* Independent reader. Destination must be new. frame_count may be
       OOA_IO_ALL_FRAMES. The returned info describes the written interval. */
    ooa_status (OOA_CALL *render_file)(ooa_io_core, const char* path, const char* output, const ooa_io_config*,
                                       uint64_t start_sample, uint64_t frame_count, ooa_io_info*, ooa_io_error*);
    /* ABI 1.1. Reports TrueHD costs, OOA_UNSUPPORTED for other codecs. */
    ooa_status (OOA_CALL *stats)(const ooa_pcm_cursor*, ooa_io_stats*);
} ooa_io_api_v1;

OOA_IO_PUBLIC ooa_status OOA_CALL ooa_io_get_api(uint32_t major, uint32_t minimum_minor,
                                                  uint32_t table_size, void* out_table);
#ifdef __cplusplus
}
#endif
#endif

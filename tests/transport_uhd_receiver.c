// SPDX-License-Identifier: Apache-2.0
// Run the pinned Amlogic frame scanner and input conversion on one period at a time.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#define ALOGV(...)
#define ALOGE(...)
#define ALOGI(...)
#define ALOGD(...)
static struct { bool debug_flag; } _dtsx_debug;

// Contiguous input in place of the Android ring. No codec or device calls.
struct ring_buffer {
    unsigned char *start_addr, *rd, *wr;
    int size;
};
typedef struct {
    bool is_iec61937, is_dtscd;
    int remain_size;
    unsigned char *inbuf;
    struct ring_buffer input_ring_buf;
    struct dtsx_frame_info {
        unsigned syncword;
        int syncword_pos, check_pos;
        bool is_little_endian;
        int dts_type4_subtype, iec61937_data_type, size;
    } frame_info;
} dtsx_dec_t;

static void ring_buffer_seek(struct ring_buffer *b, int n) {
    if (n < 0 || n > b->wr - b->rd) abort();
    b->rd += n;
}

#include "aml_scan.inc"

static void ring_buffer_read(struct ring_buffer *b, unsigned char *dst, int n) {
    if (n > MAX_DTS_FRAME_LENGTH) abort();
    ring_buffer_seek(b, n);
    memcpy(dst, b->rd - n, n);
}

int main(int argc, char **argv) {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 1;
#endif
    unsigned char data[2 * MAX_DTS_FRAME_LENGTH];
    unsigned short words[MAX_DTS_FRAME_LENGTH / 2];
    const int period = argc == 2 ? atoi(argv[1]) : 0;
    if (period < 2048 || period > (int)sizeof(data)) return 2;
    while (fread(data, 1, period, stdin) == (size_t)period) {
        dtsx_dec_t dec = {.is_iec61937 = true, .remain_size = period, .inbuf = (unsigned char *)words,
                          .input_ring_buf = {data, data, data + period, period}};
        dtsx_dec_t *dtsx_dec = &dec;
        struct ring_buffer *input_rbuffer = &dec.input_ring_buf;
        int frame_size;
#include "aml_read.inc"
        putchar(dec.frame_info.dts_type4_subtype);
        putchar(frame_size & 255);
        putchar(frame_size >> 8);
        if (fwrite(dec.inbuf, 1, frame_size, stdout) != (size_t)frame_size) return 1;
    }
    return ferror(stdin) || fflush(stdout);
}

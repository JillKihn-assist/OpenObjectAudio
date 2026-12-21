// SPDX-License-Identifier: Apache-2.0
// Run the pinned Amlogic frame scanner and input conversion on offline carriers.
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

static int read_frame(dtsx_dec_t *dtsx_dec) {
    struct ring_buffer *input_rbuffer = &dtsx_dec->input_ring_buf;
    int frame_size;
#include "aml_read.inc"
    return frame_size;
}

static int emit(unsigned start, const unsigned short *words, int size) {
    for (int i = 0; i < 4; ++i) putchar((start >> (8 * i)) & 255);
    putchar(size & 255);
    putchar(size >> 8);
    return fwrite(words, 1, size, stdout) != (size_t)size;
}

// The HAL recognises Pa/Pb once more than eight bytes are available, but
// only processes FEFE with more than twenty. For word-aligned carriers
// expose at most eight bytes of a candidate until the next write. This
// leaves a preceding FEFE header complete even when the audio starts with
// the same four bytes as Pa/Pb.
static int pending_header(const unsigned char *buf, int n) {
    for (int tail = 10; tail <= 20 && tail <= n; tail += 2)
        if (!memcmp(buf + n - tail, "\x72\xf8\x1f\x4e", 4)) return tail - 8;
    return 0;
}

// No period or fragment count is supplied. After the initial split, feed
// up to 512 bytes per write to a single scanner.
static int stream_fefe(unsigned char *data, unsigned short *words, int first, bool defer) {
    if (first < 2 || first > 512 || first % 2) return 2;
    dtsx_dec_t dec = {.is_iec61937 = true, .inbuf = (unsigned char *)words,
                      .input_ring_buf = {data, data, data, 2 * MAX_DTS_FRAME_LENGTH}};
    struct ring_buffer *b = &dec.input_ring_buf;
    unsigned base = 0;
    int pending = 0;
    for (int step = first; ; step = 512) {
        int n = (int)fread(b->wr + pending, 1, step - pending, stdin);
        // At EOF a candidate inside an unfinished audio chunk is still
        // payload. Only a scanner already waiting for that chunk may use
        // the withheld bytes: a partial FEFE header must stay unexposed.
        if (!n && (!pending || !dec.frame_info.syncword)) return ferror(stdin) || fflush(stdout);
        const int available = n + pending;
        // A short final read can complete a marker split across calls.
        const int prior = dec.remain_size < 8 ? dec.remain_size : 8;
        pending = defer && n ? pending_header(b->wr - prior, prior + available) : 0;
        n = available - pending;
        b->wr += n;
        dec.remain_size += n;
        int size;
        while ((size = read_frame(&dec)) > 0) {
            if (dec.frame_info.dts_type4_subtype != DTS_TYPE_IV_SUB_TYPE_DTS_UHD) return 2;
            // The HAL read cursor is just past the last complete carrier word.
            unsigned start = base + (unsigned)(b->rd - data) - (size + size % 2);
            if (emit(start, words, size)) return 1;
            // After an odd chunk the scanner trails the read cursor by
            // one byte. Wait for another header before scanning that tail.
            if (dec.remain_size < IEC61937_HEADER_LENGTH) break;
        }
        // Keep the scanner's position, including an odd chunk's extra byte.
        // Slide the unread data instead of emulating Android ring wraparound.
        if (b->size - (b->wr - data) <= 512) {
            int drop = dec.frame_info.check_pos;
            if (drop < 512 || drop > b->rd - data) return 2;
            b->rd -= drop;
            b->wr -= drop;
            memmove(data, data + drop, b->wr - data + pending);
            dec.frame_info.check_pos -= drop;
            base += drop;
        }
    }
}

// A second instance of the scanner in elementary-stream mode. Feed
// one captured audio chunk per call without any IEC or AU metadata.
static int stream_es(unsigned char *data, unsigned short *words) {
    dtsx_dec_t dec = {.inbuf = (unsigned char *)words,
                      .input_ring_buf = {data, data, data, 2 * MAX_DTS_FRAME_LENGTH}};
    struct ring_buffer *b = &dec.input_ring_buf;
    int lo;
    while ((lo = getchar()) != EOF) {
        int hi = getchar();
        if (hi == EOF) return 2;
        int n = lo + 256 * hi;
        if (!n || n > b->size - (b->wr - data)) return 2;
        if (fread(b->wr, 1, n, stdin) != (size_t)n) return 1;
        b->wr += n;
        dec.remain_size += n;
        int size;
        while ((size = read_frame(&dec)) > 0) {
            unsigned start = (unsigned)(b->rd - data) - size;
            if (emit(start, words, size)) return 1;
        }
    }
    return ferror(stdin) || fflush(stdout);
}

int main(int argc, char **argv) {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 1;
#endif
    unsigned char data[2 * MAX_DTS_FRAME_LENGTH];
    unsigned short words[MAX_DTS_FRAME_LENGTH / 2];
    if (argc == 3 && !strcmp(argv[1], "stream-fefe"))
        return stream_fefe(data, words, atoi(argv[2]), false);
    if (argc == 3 && !strcmp(argv[1], "stream-fefe-deferred"))
        return stream_fefe(data, words, atoi(argv[2]), true);
    if (argc == 2 && !strcmp(argv[1], "stream-es"))
        return stream_es(data, words);
    const int period = argc == 2 ? atoi(argv[1]) : 0;
    if (period < 2048 || period > (int)sizeof(data)) return 2;
    while (fread(data, 1, period, stdin) == (size_t)period) {
        dtsx_dec_t dec = {.is_iec61937 = true, .remain_size = period, .inbuf = (unsigned char *)words,
                          .input_ring_buf = {data, data, data + period, period}};
        int frame_size = read_frame(&dec);
        putchar(dec.frame_info.dts_type4_subtype);
        putchar(frame_size & 255);
        putchar(frame_size >> 8);
        if (fwrite(dec.inbuf, 1, frame_size, stdout) != (size_t)frame_size) return 1;
    }
    return ferror(stdin) || fflush(stdout);
}

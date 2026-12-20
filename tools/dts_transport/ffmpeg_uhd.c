// SPDX-License-Identifier: Apache-2.0
// Test adapter for FFmpeg 9.1 (LGPL-2.1-or-later). Include the original
// translation unit to call its private Type IV mapper and IEC writer.
#include "libavformat/spdifenc.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

// The test supplies the profile bit and byte length. FFmpeg maps the
// repetition period to a subtype and serializes the complete burst.
static int profile_one(AVFormatContext *out, AVPacket *part)
{
    IEC61937Context *ctx = out->priv_data;
    int code = spdif_dts4_subtype(ctx->pkt_offset / 4);
    if (code < 0)
        return AVERROR(EINVAL);
    ctx->data_type = IEC61937_DTSHD | (code << 8) | (1 << 11);
    ctx->length_code = part->size;
    return 0;
}

static int write_track(AVFormatContext *in, AVFormatContext *out, int lanes, int count, int delay)
{
    // The fixture has an unrelated PCM track followed by one DTS-UHD track.
    const AVStream *track = in->streams[1];
    const int base = track->codecpar->sample_rate;
    if (base != 44100 && base != 48000)
        return 1;
    // MP4 signals the base rate even for 2x/4x XLL. At 4x carrier rate
    // each group of two lanes contributes one IEC 60958 frame per tick.
    const AVRational tick = {1, base * 4 * (lanes / 2)};
    const AVRational sequence = {count, tick.den};
    IEC61937Context *ctx = out->priv_data;
    AVPacket au = {0};
    int ret;
    while ((ret = av_read_frame(in, &au)) >= 0) {
        if (au.stream_index == 1) {
            const int64_t period = av_rescale_q(au.duration, track->time_base, sequence);
            if (period <= 0 || period > 16384 || au.size < count ||
                av_compare_ts(period, sequence, au.duration, track->time_base) ||
                av_compare_ts(avio_tell(out->pb) / 4, tick, au.pts, track->time_base))
                break;
            ctx->pkt_offset = (int)period * 4;
            // OOA's raw FTOC mapping. Take the ceiling of the remaining
            // bytes per remaining burst. Table 7 defines the control byte.
            int pos = 0;
            for (int i = 0; i < count; ++i) {
                _Alignas(uint16_t) uint8_t bytes[65536];
                const int left = count - i;
                const int n = 1 + (au.size - pos - 1) / left;
                // Reserve the preamble, four zero subframes and one MBControl.
                if (n > ctx->pkt_offset - BURST_HEADER_SIZE - 8 - 1)
                    break;
                bytes[0] = (av_log2(count) << 5) | (i << 2) | av_log2(8 / delay);
                memcpy(bytes + 1, au.data + pos, n);
                AVPacket part = {.data = bytes, .size = n + 1};
                if (spdif_write_packet(out, &part) < 0)
                    break;
                pos += n;
            }
            if (pos != au.size)
                break;
        }
        av_packet_unref(&au);
    }
    av_packet_unref(&au);
    return ret != AVERROR_EOF || avio_tell(out->pb) <= 0;
}

int main(int argc, char **argv)
{
    if (argc != 5)
        return 1;
    for (int i = 2; i < argc; ++i)
        if (strlen(argv[i]) != 1 || !strchr(i == 2 ? "28" : "1248", argv[i][0]))
            return 1;
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) == -1)
        return 1;
#endif
    AVFormatContext *in = NULL;
    IEC61937Context ctx = {.header_info = profile_one};
    AVFormatContext out = {.priv_data = &ctx};
    int error = 1;
    if (avformat_open_input(&in, argv[1], av_find_input_format("mov"), NULL) >= 0 &&
        in->nb_streams == 2 && avio_open_dyn_buf(&out.pb) >= 0) {
        error = write_track(in, &out, atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
        uint8_t *wire = NULL;
        const int size = avio_close_dyn_buf(out.pb, &wire);
        if (!error)
            error = size <= 0 || fwrite(wire, 1, size, stdout) != (size_t)size || fflush(stdout);
        av_free(wire);
        spdif_deinit(&out);
    }
    avformat_close_input(&in);
    return error;
}

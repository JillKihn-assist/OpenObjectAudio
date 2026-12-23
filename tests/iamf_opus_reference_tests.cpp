// SPDX-License-Identifier: Apache-2.0
// IamfReader's Opus output against FFmpeg's own Opus decoder (libavcodec from
// the pinned FFmpeg release, built without libopus by
// tools/build_ffmpeg_backend.py --opus-reference): an independent
// implementation decoding the same packets of every stream of
// tests/fixtures/iamf_opus.hpp, from the start and after seeks with the same
// pre-roll, the same trims and the same discarded samples. Rule for each
// compared span of at least 480 samples, FFmpeg's output as the reference:
// - the Opus conformance comparison passes: opus_compare quality >= 0, the
//   criterion RFC 6716 section 6 sets for a decoder's output against the
//   reference decoder's;
// - CELT lines up exactly: of the shifts within 48 samples, none matches
//   better than none, and the signal to difference ratio is at least 80 dB;
// - SILK and hybrid line up within 3 samples with at least 20 dB there. Their
//   output passes a resampler that RFC 6716 leaves to the implementation
//   (libopus has its own, FFmpeg uses libswresample), so the two decoders are
//   a few samples and a filter response apart.
#include "fixtures/iamf_opus.hpp"
#include "fixtures/opus_compare.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/version.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}

#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace iamf_opus_fixture;
using iamf_fixture::Bytes;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr);                        \
    } while (false)

namespace {

// A fresh libavcodec Opus decoder. Its OpusHead has no pre-skip, so the
// decoder delivers every decoded sample and the trims apply as for libopus.
class FfmpegOpus {
public:
    explicit FfmpegOpus(unsigned channels) : channels_(channels) {
        const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_OPUS);
        CHECK(codec && std::string(codec->name) == "opus");
        context_ = avcodec_alloc_context3(codec);
        CHECK(context_);
        constexpr int size = 19; // RFC 7845 section 5.1, channel mapping family 0.
        context_->extradata = static_cast<std::uint8_t*>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
        CHECK(context_->extradata);
        context_->extradata_size = size;
        std::memcpy(context_->extradata, "OpusHead", 8);
        context_->extradata[8] = 1;
        // FFmpeg 9.0.2 computes both CELT delay pointers on a hybrid packet.
        // Request two output planes and verify the duplicate before reducing mono.
        context_->extradata[9] = 2;
        const std::uint32_t input_rate = rate;
        for (int i = 0; i < 4; ++i) context_->extradata[12 + i] = static_cast<std::uint8_t>(input_rate >> (8 * i));
        context_->sample_rate = static_cast<int>(rate);
        av_channel_layout_default(&context_->ch_layout, 2);
        CHECK(avcodec_open2(context_, codec, nullptr) == 0);
        packet_ = av_packet_alloc();
        frame_ = av_frame_alloc();
        CHECK(packet_ && frame_);
    }
    FfmpegOpus(const FfmpegOpus&) = delete;
    FfmpegOpus& operator=(const FfmpegOpus&) = delete;
    ~FfmpegOpus() {
        av_frame_free(&frame_);
        av_packet_free(&packet_);
        avcodec_free_context(&context_);
    }

    void operator()(const Bytes& packet, std::vector<float>& out) {
        CHECK(av_new_packet(packet_, static_cast<int>(packet.size())) == 0);
        std::memcpy(packet_->data, packet.data(), packet.size());
        CHECK(avcodec_send_packet(context_, packet_) == 0);
        av_packet_unref(packet_);
        for (;;) {
            const int received = avcodec_receive_frame(context_, frame_);
            if (received == AVERROR(EAGAIN)) break;
            CHECK(received == 0);
            CHECK(frame_->format == AV_SAMPLE_FMT_FLTP && frame_->ch_layout.nb_channels == 2);
            if (channels_ == 1)
                CHECK(std::memcmp(frame_->extended_data[0], frame_->extended_data[1],
                                  sizeof(float) * frame_->nb_samples) == 0);
            for (int n = 0; n < frame_->nb_samples; ++n)
                for (unsigned c = 0; c < channels_; ++c)
                    out.push_back(reinterpret_cast<const float*>(frame_->extended_data[c])[n]);
            av_frame_unref(frame_);
        }
    }

private:
    unsigned channels_;
    AVCodecContext* context_{};
    AVPacket* packet_{};
    AVFrame* frame_{};
};

std::vector<float> ffmpeg(const Encoded& e, std::size_t first = 0, std::size_t p = 0) {
    FfmpegOpus decoder(e.settings.channels);
    return trimmed(e, first, p, decoder);
}

// Compares `actual` with the reference over their whole length, prints one
// row and applies the rule.
void compare(const std::string& label, Mode mode, const std::vector<float>& reference, const std::vector<float>& actual,
             unsigned channels) {
    CHECK(reference.size() == actual.size());
    const std::size_t n = actual.size();
    std::cout << label << " | " << n / channels;
    if (n < channels * opus_compare::window_size) {
        std::cout << " | - | - | - | -\n";
        return;
    }
    const double q = opus_compare::quality(reference, actual, n, int(channels));
    // The shift of the reference, within 48 samples, that matches best.
    const std::size_t from = channels * 48, to = n - channels * 48;
    std::ptrdiff_t best = 0;
    double best_snr = -INFINITY;
    for (std::ptrdiff_t lag = -48; lag <= 48; ++lag) {
        const double s = snr_db(reference, actual, from, to, lag * std::ptrdiff_t(channels));
        if (s > best_snr) best_snr = s, best = lag;
    }
    std::cout << " | " << std::fixed << std::setprecision(1) << q << " | " << snr_db(reference, actual, 0, n) << " | "
              << best << " | " << best_snr << '\n';
    CHECK(q >= 0);
    if (mode == Mode::celt)
        CHECK(best == 0 && best_snr >= 80);
    else
        CHECK(std::abs(best) <= 3 && best_snr >= 20);
}

void decoding_from_the_start() {
    std::cout << "stream | samples | opus_compare quality | SNR to FFmpeg (dB) | best shift | SNR there (dB)\n";
    for (const auto& s : streams()) {
        const auto e = encode(s, rate);
        const auto reference = ffmpeg(e);
        CHECK(reference.size() == e.source.size());
        compare(s.label, s.mode, reference, valid(decode(e.sequence.raw())), s.channels);
    }
}

void seeking_with_the_same_preroll() {
    std::cout << "stream, seek to | samples | opus_compare quality | SNR to FFmpeg (dB) | best shift | SNR there (dB)\n";
    std::uint32_t lcg = 54321;
    for (const auto& s : streams()) {
        const auto e = encode(s, rate);
        const std::size_t total = e.source.size() / s.channels, reach = std::size_t(-e.roll);
        std::vector<std::size_t> positions{1, (reach + 1) * s.frame - e.pre_skip + 5};
        for (int i = 0; i < 2; ++i) {
            lcg = lcg * 1664525u + 1013904223u;
            positions.push_back(4800 + lcg % (total - 14400));
        }
        positions.push_back(total - 1);
        for (const auto p : positions) {
            std::size_t first = 0;
            const auto ours = seek(e, p, true, first);
            compare(std::string(s.label) + ", " + std::to_string(p), s.mode, ffmpeg(e, first, p), ours, s.channels);
        }
    }
}

} // namespace

int main() {
    try {
        std::cout << "FFmpeg " << av_version_info() << ", libavcodec " << LIBAVCODEC_IDENT << '\n';
        decoding_from_the_start();
        seeking_with_the_same_preroll();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

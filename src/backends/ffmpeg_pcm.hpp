// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_source.hpp"

struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace ooa::eac3 {

// One libavcodec history per coded source. Channel order, timing and
// metadata are reported in original stream coordinates.
class FfmpegPcm {
public:
    FfmpegPcm() = default;
    ~FfmpegPcm();
    FfmpegPcm(const FfmpegPcm&) = delete;
    FfmpegPcm& operator=(const FfmpegPcm&) = delete;

    void open(bool consistent_noise, std::uint64_t offset);
    ParseStatus read(const SelectedFrame& input, Regions& regions, std::uint64_t origin);
    float* plane(unsigned coded_channel) const noexcept { return planes[coded_channel]; }
private:
    void prepare_packet(const SelectedFrame&, const Regions&, std::uint64_t origin);
    AVCodecContext* context{};
    AVFrame* frame{};
    AVPacket* packet{};
    AVFrame* extra{};
    std::array<float*, 6> planes{};
};

} // namespace ooa::eac3

// SPDX-License-Identifier: Apache-2.0
#pragma once
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}
#include <ooa/eac3_stream_framer.hpp>
#include <deque>
#include <filesystem>
#include <optional>
#include <memory>
#include <span>
#include <vector>

namespace cli {
void av_check(int status, const char *operation);

struct PacketDelete {
    void operator()(AVPacket *p) const { av_packet_free(&p); }
};
using Packet = std::unique_ptr<AVPacket, PacketDelete>;
Packet make_packet();

struct PacketSamples {
    int64_t count{};
    std::optional<uint64_t> first_primary; // Byte offset within this demuxed packet.
};

class InputFile {
  public:
    explicit InputFile(const std::filesystem::path &path);
    ~InputFile();
    InputFile(const InputFile &) = delete;
    bool read(AVPacket *packet, PacketSamples &samples);
    const AVStream &stream() const { return *context_->streams[index_]; }
    const char *format() const { return context_->iformat->name; }
    bool raw() const;
    bool mov() const;

  private:
    struct PendingPacket {
        Packet packet;
        uint64_t begin, end;
        PacketSamples samples;
    };
    bool read_demuxed(AVPacket *packet);
    void map_samples(const AVPacket &packet);

    AVFormatContext *context_{};
    int index_{};
    ooa::Eac3StreamFramer framer_;
    std::deque<PendingPacket> pending_;
    uint64_t packet_end_{}, framed_end_{};
};

struct Plane {
    const float *data;
    uint32_t stride;
};
class WaveFile {
  public:
    WaveFile(const std::filesystem::path &, int rate, int channels, uint64_t ordered_wave_mask);
    ~WaveFile();
    WaveFile(const WaveFile &) = delete;
    void append(std::span<const Plane> planes, uint32_t offset, uint32_t count);
    void close();
    int64_t samples() const { return written_; }

  private:
    AVFormatContext *context_{};
    Packet packet_;
    AVCodecContext *encoder_{};
    AVFrame *frame_{};
    int channels_;
    int64_t written_{};
};

// Files remain private until the decoder, renderer and all trailers succeed.
class Outputs {
  public:
    explicit Outputs(const std::filesystem::path &first, bool overwrite);
    ~Outputs();
    std::filesystem::path stage(const std::filesystem::path &final);
    void publish();

  private:
    std::filesystem::path directory_;
    std::vector<std::filesystem::path> finals_;
    bool overwrite_;
};
} // namespace cli

// SPDX-License-Identifier: Apache-2.0
#pragma once
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}
#include <ooa/eac3_stream_framer.hpp>
#include <ooa/ooa.h>
#include <deque>
#include <filesystem>
#include <functional>
#include <optional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace cli {
void av_check(int status, const char *operation);

struct InputError : std::runtime_error {
    ooa_status status;
    const char *stage;
    std::optional<uint64_t> offset;
    InputError(ooa_status code, const char *operation, std::optional<uint64_t> pos, const std::string &message)
        : std::runtime_error(message), status(code), stage(operation), offset(pos) {}
};

struct PacketDelete {
    void operator()(AVPacket *p) const { av_packet_free(&p); }
};
using Packet = std::unique_ptr<AVPacket, PacketDelete>;
Packet make_packet();

struct InputContextDelete {
    void operator()(AVFormatContext *p) const { avformat_close_input(&p); }
};
class MatroskaTiming;
struct InputContext {
    std::unique_ptr<AVFormatContext, InputContextDelete> format;
    std::unique_ptr<MatroskaTiming> timing;
    InputContext();
    InputContext(InputContext &&) noexcept;
    ~InputContext();
    void reset();
    AVFormatContext *operator->() const { return format.get(); }
    AVFormatContext &operator*() const { return *format; }
    explicit operator bool() const { return bool(format); }
};
InputContext open_input(const std::filesystem::path &path, bool ignore_editlist = false);
bool supported_audio(const AVCodecParameters &codec);
bool is_mov(const AVFormatContext &context);

struct PacketSamples {
    int64_t count{};
    std::optional<uint64_t> first_primary; // Byte offset within this demuxed packet.
    int rate{}; // PCM clock of the mapped primary frames, or -1 for a change within the packet.
    int64_t block_leading{}, block_trailing{};
};

// Independent file tools may supply a codec with complete access units per
// packet. AC-3 family streams use the incremental framer for split syncframes.
struct PacketCodec {
    const char *name;
    bool (*supports)(const AVCodecParameters &);
    std::function<int64_t(const AVPacket &, int sample_rate, unsigned frames_per_au)> sample_count;
    bool ignore_editlist{};
};

class InputFile {
  public:
    InputFile(const std::filesystem::path &path, std::optional<unsigned> stream_index,
              PacketCodec codec = {"AC-3/E-AC-3", supported_audio, nullptr});
    InputFile(InputContext input, std::optional<unsigned> stream_index, PacketCodec codec);
    // Coded-stream tools consume demuxed payloads directly, without sample
    // mapping or trimming. Choose this or read() for the lifetime of the input.
    bool read_demuxed(AVPacket *packet);
    // Preview a queued MOV packet or the next Matroska Block's first
    // lace without consuming it. Null between laces and at EOF.
    const AVPacket *peek_block_start();
    bool read(AVPacket *packet, PacketSamples &samples, bool apply_padding = true,
              unsigned frames_per_au = 0, int pcm_rate = 0);
    const AVStream &stream() const { return *context_->streams[index_]; }
    const char *format() const { return context_->iformat->name; }
    bool raw() const;
    bool mov() const;
    bool matroska() const;
    int64_t codec_delay_ns() const { return delay_ns_; }

  private:
    struct PendingPacket {
        Packet packet;
        uint64_t begin, end;
        PacketSamples samples;
        unsigned laces{1};
        int64_t padding_ns{};
    };
    bool queue_packet();
    void map_samples(const AVPacket &packet);
    void apply_block_padding(size_t laces);

    InputContext context_;
    decltype(PacketCodec::sample_count) count_packet_samples_;
    int index_{};
    int64_t delay_ns_{};
    ooa::Eac3StreamFramer framer_;
    std::deque<PendingPacket> pending_;
    size_t ready_{};
    bool eof_{};
    uint64_t packet_end_{}, framed_end_{};
};

struct Plane {
    const float *data;
    uint32_t stride;
};
uint64_t ordered_mask(const std::vector<uint32_t> &roles);
class WaveFile {
  public:
    WaveFile(const std::filesystem::path &, int rate, int channels, uint64_t ordered_wave_mask);
    ~WaveFile();
    WaveFile(const WaveFile &) = delete;
    void append(std::span<const Plane> planes, uint32_t offset, uint32_t count);
    // Movie edits may place a later decoded range before an earlier one.
    // Destinations must partition [0, samples()) when writing completes.
    void position(int64_t sample);
    void silence(int64_t count);
    void close();
    int64_t samples() const { return written_; }

  private:
    AVFormatContext *context_{};
    Packet packet_;
    AVCodecContext *encoder_{};
    AVFrame *frame_{};
    int channels_;
    int64_t written_{}, data_start_{};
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

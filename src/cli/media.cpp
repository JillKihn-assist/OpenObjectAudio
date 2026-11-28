// SPDX-License-Identifier: Apache-2.0
#include "media.hpp"
extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}
#include <algorithm>

#include <cstring>
#include <limits>
#include <random>
#include <stdexcept>
#include <string_view>

namespace cli {
namespace fs = std::filesystem;
void av_check(int code, const char *operation) {
    if (code >= 0) return;
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, text, sizeof(text));
    throw std::runtime_error(std::string(operation) + ": " + text);
}
Packet make_packet() {
    Packet packet(av_packet_alloc());
    if (!packet) throw std::bad_alloc();
    return packet;
}
bool InputFile::raw() const {
    return std::string_view(format()) == "ac3" || std::string_view(format()) == "eac3";
}
bool InputFile::mov() const {
    return std::string_view(format()).starts_with("mov,");
}

InputContext open_input(const fs::path &path) {
    if (!fs::is_regular_file(path)) throw std::runtime_error("input must be a local regular file");
    const auto filename = fs::absolute(path).string();
    auto *context = avformat_alloc_context();
    if (!context) throw std::bad_alloc();
    // Preserve original container samples. The session frames raw byte chunks.
    context->flags |= AVFMT_FLAG_NOPARSE | AVFMT_FLAG_NOFILLIN;
    const int status = avformat_open_input(&context, filename.c_str(), nullptr, nullptr);
    InputContext input(context);
    av_check(status, "open input");
    return input;
}

bool supported_audio(const AVCodecParameters &codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO &&
           (codec.codec_id == AV_CODEC_ID_EAC3 || codec.codec_id == AV_CODEC_ID_AC3);
}

InputFile::InputFile(const fs::path &path, std::optional<unsigned> stream_index)
    : context_(open_input(path)) {
    if (stream_index) {
        if (*stream_index >= context_->nb_streams)
            throw std::runtime_error("stream index " + std::to_string(*stream_index) + " is not in the input");
        index_ = context_->streams[*stream_index]->index;
        const auto &codec = *stream().codecpar;
        if (codec.codec_type != AVMEDIA_TYPE_AUDIO)
            throw std::runtime_error("stream " + std::to_string(index_) + " is not audio");
        if (!supported_audio(codec))
            throw std::runtime_error("unsupported audio codec for stream " + std::to_string(index_) +
                                     ": " + avcodec_get_name(codec.codec_id));
    } else {
        index_ = -1;
        for (unsigned i = 0; i < context_->nb_streams; ++i) {
            const auto &candidate = *context_->streams[i];
            if (!supported_audio(*candidate.codecpar)) continue;
            if (index_ >= 0)
                throw std::runtime_error("multiple AC-3/E-AC-3 audio tracks; list with 'ooa tracks INPUT' "
                                         "and select one with --stream N");
            index_ = candidate.index;
        }
        if (index_ < 0) throw std::runtime_error("no AC-3/E-AC-3 audio track");
    }
    const auto *par = stream().codecpar;
    if (av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_ENCRYPTION_INIT_INFO))
        throw std::runtime_error("encrypted audio track");
}

bool InputFile::read_demuxed(AVPacket *packet) {
    for (;;) {
        av_packet_unref(packet);
        int status = av_read_frame(context_.get(), packet);
        if (status == AVERROR_EOF) {
            av_check(context_->pb->error, "read input");
            if (mov()) {
                // MOV may report clean EOF while a complete indexed sample is absent.
                // Check byte extents after reading, including any discovered fragment indexes.
                const int64_t bytes = avio_size(context_->pb);
                if (bytes < 0) av_check(static_cast<int>(bytes), "read MOV file size");
                auto *track = context_->streams[index_];
                const int entries = avformat_index_get_entries_count(track);
                for (int i = 0; i < entries; ++i) {
                    const auto *entry = avformat_index_get_entry(track, i);
                    if (entry->pos < 0 || entry->size < 0 || entry->pos > bytes ||
                        entry->size > bytes - entry->pos)
                        throw std::runtime_error("truncated MOV audio sample at byte " +
                                                 std::to_string(entry->pos));
                }
            }
            return false;
        }
        av_check(status, "demux packet");
        if (packet->stream_index != index_) continue;
        if (av_packet_get_side_data(packet, AV_PKT_DATA_ENCRYPTION_INFO, nullptr))
            throw std::runtime_error("encrypted audio packet");
        if (packet->flags & AV_PKT_FLAG_CORRUPT)
            throw std::runtime_error("demuxer flagged corrupt audio packet");
        if (packet->size > 0) return true;
    }
}
// Attribute each primary frame to the packet containing its syncword. A WAVE
// read may finish mid-frame, so retain that packet until the header and payload
// complete. Dependent frames share the primary's sample interval.
void InputFile::map_samples(const AVPacket &packet) {
    auto bytes = std::span<const uint8_t>(packet.data, packet.size);
    while (!bytes.empty()) {
        const auto frame = framer_.push(bytes);
        if (frame.status == ooa::Eac3FramingStatus::error)
            throw std::runtime_error("invalid container syncframe at elementary byte " +
                                     std::to_string(frame.byte_offset));
        bytes = bytes.subspan(frame.consumed_bytes);
        if (frame.status == ooa::Eac3FramingStatus::need_input) break;
        const auto &header = frame.frame.header;
        if (header.stream_type != ooa::Eac3StreamType::dependent && header.substream_id == 0) {
            auto owner = std::ranges::upper_bound(pending_, frame.byte_offset, {}, &PendingPacket::end);
            if (!owner->samples.first_primary) owner->samples.first_primary = frame.byte_offset - owner->begin;
            owner->samples.count += header.sample_count();
        }
        framed_end_ = frame.byte_offset + frame.frame.bytes.size();
    }
}

bool InputFile::read(AVPacket *packet, PacketSamples &samples) {
    if (raw() || mov()) {
        // The BMFF decoder validates every sample against the six-block AU contract.
        samples = mov() ? PacketSamples{6 * 256, 0} : PacketSamples{};
        return read_demuxed(packet);
    }
    while (pending_.empty() || pending_.front().end > framed_end_) {
        auto next = make_packet();
        if (!read_demuxed(next.get())) {
            const auto end = framer_.finish();
            if (end.status == ooa::Eac3FramingStatus::error)
                throw std::runtime_error("truncated container syncframe at elementary byte " +
                                         std::to_string(end.byte_offset));
            return false;
        }
        const auto begin = packet_end_;
        packet_end_ += static_cast<unsigned>(next->size);
        pending_.push_back({std::move(next), begin, packet_end_, {}});
        map_samples(*pending_.back().packet);
    }
    auto &first = pending_.front();
    av_packet_unref(packet);
    av_packet_move_ref(packet, first.packet.get());
    samples = first.samples;
    pending_.pop_front();
    return true;
}

WaveFile::WaveFile(const fs::path &path, int rate, int channels, uint64_t mask)
    : packet_(make_packet()), channels_(channels) {
    av_check(avformat_alloc_output_context2(&context_, nullptr, "wav", nullptr), "create WAVE");
    try {
        context_->flags |= AVFMT_FLAG_BITEXACT;
        auto *stream = avformat_new_stream(context_, nullptr);
        if (!stream) throw std::bad_alloc();
        const auto *codec = avcodec_find_encoder(AV_CODEC_ID_PCM_F32LE);
        if (!codec) throw std::runtime_error("FFmpeg float PCM encoder unavailable");
        encoder_ = avcodec_alloc_context3(codec);
        frame_ = av_frame_alloc();
        if (!encoder_ || !frame_) throw std::bad_alloc();
        encoder_->sample_rate = rate;
        encoder_->sample_fmt = AV_SAMPLE_FMT_FLT;
        encoder_->time_base = {1, rate};
        encoder_->ch_layout.nb_channels = channels;
        if (mask) av_check(av_channel_layout_from_mask(&encoder_->ch_layout, mask), "set output layout");
        av_check(avcodec_open2(encoder_, codec, nullptr), "open PCM encoder");
        av_check(avcodec_parameters_from_context(stream->codecpar, encoder_), "copy PCM parameters");
        stream->time_base = encoder_->time_base;
        av_check(av_opt_set(context_->priv_data, "rf64", "auto", 0), "set RF64");
        av_check(avio_open(&context_->pb, path.string().c_str(), AVIO_FLAG_WRITE), "open WAVE");
        av_check(avformat_write_header(context_, nullptr), "write WAVE header");
    } catch (...) {
        av_frame_free(&frame_);
        avcodec_free_context(&encoder_);
        avio_closep(&context_->pb);
        avformat_free_context(context_);
        throw;
    }
}
WaveFile::~WaveFile() {
    av_frame_free(&frame_);
    avcodec_free_context(&encoder_);
    if (context_) {
        avio_closep(&context_->pb);
        avformat_free_context(context_);
    }
}
void WaveFile::append(std::span<const Plane> planes, uint32_t offset, uint32_t count) {
    if (count == 0) return;
    if (planes.size() != static_cast<size_t>(channels_) || !channels_ ||
        count > std::numeric_limits<int>::max() / 4 / channels_ ||
        written_ > std::numeric_limits<int64_t>::max() - count)
        throw std::runtime_error("WAVE block size overflow");
    av_frame_unref(frame_);
    frame_->format = encoder_->sample_fmt;
    frame_->sample_rate = encoder_->sample_rate;
    frame_->nb_samples = static_cast<int>(count);
    frame_->pts = written_;
    av_check(av_channel_layout_copy(&frame_->ch_layout, &encoder_->ch_layout), "copy PCM layout");
    av_check(av_frame_get_buffer(frame_, 0), "allocate PCM frame");
    auto *dest = reinterpret_cast<float *>(frame_->data[0]);
    for (uint32_t i = 0; i < count; ++i)
        for (auto plane : planes)
            *dest++ = plane.data[(static_cast<size_t>(offset) + i) * plane.stride];
    av_check(avcodec_send_frame(encoder_, frame_), "encode float PCM");
    av_check(avcodec_receive_packet(encoder_, packet_.get()), "receive float PCM");
    av_check(av_write_frame(context_, packet_.get()), "write PCM packet");
    av_check(context_->pb->error, "write WAVE");
    written_ += count;
}
void WaveFile::close() {
    av_check(av_write_trailer(context_), "finalize WAVE");
    av_check(context_->pb->error, "flush WAVE");
    av_check(avio_closep(&context_->pb), "close WAVE");
    avformat_free_context(context_);
    context_ = nullptr;
}

Outputs::Outputs(const fs::path &first, bool overwrite) : overwrite_(overwrite) {
    const auto parent = fs::absolute(first).parent_path();
    std::random_device rng;
    do {
        directory_ = parent / (".ooa-" + std::to_string(rng()) + "-" + std::to_string(rng()));
    } while (!fs::create_directory(directory_));
}
Outputs::~Outputs() {
    std::error_code ec;
    if (!directory_.empty()) fs::remove_all(directory_, ec);
}
fs::path Outputs::stage(const fs::path &path) {
    const auto final = fs::absolute(path);
    if (fs::exists(fs::symlink_status(final)) &&
        (!overwrite_ || !fs::is_regular_file(fs::symlink_status(final))))
        throw std::runtime_error("output exists: " + final.string());
    auto staged = directory_ / std::to_string(finals_.size());
    finals_.push_back(final);
    return staged;
}
void Outputs::publish() {
    std::vector<size_t> archived, installed;
    archived.reserve(finals_.size());
    installed.reserve(finals_.size());
    // Reserve every destination before replacing a WAVE and its sidecar.
    struct Reservations {
        std::vector<fs::path> paths;
        ~Reservations() {
            std::error_code ec;
            for (const auto &path : paths)
                fs::remove(path, ec);
        }
    } reservations;
    reservations.paths.reserve(finals_.size());
    for (const auto &final : finals_) {
        auto lock = final.parent_path() / ("." + final.filename().string() + ".ooa-publish");
        if (!fs::create_directory(lock))
            throw std::runtime_error("output has an active publication: " + lock.string());
        reservations.paths.push_back(std::move(lock));
    }
    try {
        for (size_t i = 0; i < finals_.size(); ++i) {
            const auto name = std::to_string(i);
            if (overwrite_ && fs::exists(fs::symlink_status(finals_[i]))) {
                if (!fs::is_regular_file(fs::symlink_status(finals_[i])))
                    throw std::runtime_error("output is not a regular file");
                fs::rename(finals_[i], directory_ / ("old-" + name));
                archived.push_back(i);
            }
            // link() publishes the complete file and atomically refuses an existing name.
            fs::create_hard_link(directory_ / name, finals_[i]);
            installed.push_back(i);
        }
    } catch (...) {
        try {
            for (auto i : installed)
                fs::remove(finals_[i]);
            for (auto i : archived)
                fs::rename(directory_ / ("old-" + std::to_string(i)), finals_[i]);
        } catch (const fs::filesystem_error &e) {
            const auto retained = std::move(directory_);
            directory_.clear();
            throw std::runtime_error(std::string(e.what()) + "; previous output retained in " +
                                     retained.string());
        }
        throw;
    }
}
} // namespace cli

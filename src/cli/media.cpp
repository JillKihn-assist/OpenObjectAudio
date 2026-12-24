// SPDX-License-Identifier: Apache-2.0
#include "media.hpp"
#include "matroska_timing.hpp"
#include "wave_stream.hpp"
#include "../byte_order.hpp"
#include "../container/sample_time.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace cli {
namespace fs = std::filesystem;

// The raw stream and the sole WAVE data chunk are contiguous byte ranges.
// Packet boundaries are independent of syncframes and access units.
struct NativeInput {
    std::ifstream file;
    const char *name;
    uint64_t position, remaining;

    bool read(AVPacket *packet) {
        av_packet_unref(packet);
        if (!remaining) return false;
        const int count = static_cast<int>(std::min<uint64_t>(remaining, 4096));
        av_check(av_new_packet(packet, count), "allocate input packet");
        packet->pos = static_cast<int64_t>(position);
        if (!file.read(reinterpret_cast<char *>(packet->data), count)) {
            const auto offset = position + static_cast<uint64_t>(file.gcount());
            throw InputError(file.eof() ? OOA_TRUNCATED : OOA_IO_ERROR, "read", offset,
                             "short audio read at byte " + std::to_string(offset));
        }
        position += count;
        remaining -= count;
        return true;
    }
};

namespace {
std::optional<uint64_t> file_position(int64_t pos) {
    return pos >= 0 ? std::optional<uint64_t>(pos) : std::nullopt;
}
std::string av_message(int code) {
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(code, text, sizeof(text));
    return text;
}
struct Dictionary {
    AVDictionary *entries{};
    ~Dictionary() { av_dict_free(&entries); }
};
bool is_matroska(const AVFormatContext &context) {
    return std::string_view(context.iformat->name) == "matroska,webm";
}

struct RawTrack {
    AVCodecID codec;
    ooa::Eac3SyncframeHeader first;
};
std::optional<RawTrack> raw_track(std::span<const uint8_t> bytes) {
    const auto first = ooa::parse_eac3_syncframe_header(bytes);
    if (first.error == ooa::Eac3Error::invalid_syncword) return {};
    if (first.error == ooa::Eac3Error::truncated_header) {
        if (bytes.size() < 2 || !((bytes[0] == 0x0b && bytes[1] == 0x77) ||
                                  (bytes[0] == 0x77 && bytes[1] == 0x0b))) return {};
        throw RawHeaderError(OOA_TRUNCATED, first.error, "truncated AC-3/E-AC-3 header at byte 0");
    }
    if (first.error != ooa::Eac3Error::none)
        throw RawHeaderError(first.error == ooa::Eac3Error::unsupported_bitstream_id ? OOA_UNSUPPORTED : OOA_CORRUPT,
                             first.error, "invalid AC-3/E-AC-3 header at byte 0");

    // An AC-3 core can open an E-AC-3 programme. The next header fits
    // in the probe even after the longest AC-3 syncframe (3840 bytes).
    if (first.header.stream_type != ooa::Eac3StreamType::ac3_core)
        return RawTrack{AV_CODEC_ID_EAC3, first.header};
    if (first.header.frame_bytes < bytes.size()) {
        const auto next = ooa::parse_eac3_syncframe_header(bytes.subspan(first.header.frame_bytes));
        if (next.error == ooa::Eac3Error::none &&
            (next.header.stream_type == ooa::Eac3StreamType::dependent || next.header.substream_id))
            return RawTrack{AV_CODEC_ID_EAC3, first.header};
    }
    return RawTrack{AV_CODEC_ID_AC3, first.header};
}

InputContext open_native(const fs::path &path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = file.tellg();
    if (length < 0) throw std::runtime_error("cannot open audio input");
    constexpr std::size_t probe_bytes = 4096;
    std::array<uint8_t, probe_bytes + AVPROBE_PADDING_SIZE> prefix{};
    const auto count = std::min<std::streamoff>(length, probe_bytes);
    if (!file.seekg(0).read(reinterpret_cast<char *>(prefix.data()), count))
        throw std::runtime_error("cannot read audio header");
    // A leading MOV box size can also begin with an AC-3 syncword.
    // Prefer a recognized container when the first box fits the file.
    if (count >= 8 && ooa::read_be<uint32_t>(prefix.data()) <= length) {
        AVProbeData probe{"", prefix.data(), static_cast<int>(count), nullptr};
        int score = AVPROBE_SCORE_RETRY;
        if (const auto *format = av_probe_input_format2(&probe, 1, &score);
            format && std::string_view(format->name).starts_with("mov,")) return {};
    }
    const auto raw = raw_track(std::span(prefix).first(static_cast<size_t>(count)));
    const auto wave = raw ? std::nullopt : wave_input(file);
    if (!raw && !wave) return {};

    // Keep one directory representation for stream selection and metadata.
    // No demuxer is opened for these streams.
    InputContext input;
    input.format.reset(avformat_alloc_context());
    if (!input) throw std::bad_alloc();
    auto *stream = avformat_new_stream(input.format.get(), nullptr);
    if (!stream) throw std::bad_alloc();
    if (wave) {
        describe_wave(*stream, *wave);
    } else {
        auto &codec = *stream->codecpar;
        codec.codec_type = AVMEDIA_TYPE_AUDIO;
        codec.codec_id = raw->codec;
        codec.sample_rate = static_cast<int>(raw->first.sample_rate_hz);
        codec.ch_layout.nb_channels = static_cast<int>(raw->first.channel_count());
        stream->time_base = {1, codec.sample_rate};
    }
    const auto start = wave ? wave->offset : 0;
    const auto size = wave ? wave->size : static_cast<uint64_t>(length);
    if (!file.seekg(static_cast<std::streamoff>(start))) throw std::runtime_error("cannot seek to audio payload");
    input.native = std::make_unique<NativeInput>(std::move(file), wave ? "wav" : avcodec_get_name(raw->codec),
                                                 start, size);
    return input;
}
}
InputContext::InputContext() = default;
InputContext::InputContext(InputContext &&) noexcept = default;
InputContext::~InputContext() = default;
const char *InputContext::name() const {
    return native ? native->name : format->iformat->name;
}
void InputContext::reset() {
    native.reset();
    timing.reset();
    format.reset();
}

void av_check(int code, const char *operation) {
    if (code >= 0) return;
    throw std::runtime_error(std::string(operation) + ": " + av_message(code));
}
Packet make_packet() {
    Packet packet(av_packet_alloc());
    if (!packet) throw std::bad_alloc();
    return packet;
}
bool InputFile::raw() const {
    return std::string_view(format()) == "ac3" || std::string_view(format()) == "eac3";
}
bool is_mov(const AVFormatContext &context) {
    return context.iformat && std::string_view(context.iformat->name).starts_with("mov,");
}
bool InputFile::mov() const {
    return is_mov(*context_);
}
bool InputFile::matroska() const {
    return bool(context_.timing);
}
InputContext open_input(const fs::path &path, bool ignore_editlist) {
    if (!fs::is_regular_file(path)) throw std::runtime_error("input must be a local regular file");
    if (auto native = open_native(path)) return native;
    const auto filename = utf8_path(fs::absolute(path));
    Dictionary options;
    av_check(av_dict_set(&options.entries, "format_whitelist", "mov,matroska", 0), "select container formats");
    if (ignore_editlist)
        av_check(av_dict_set(&options.entries, "ignore_editlist", "1", 0), "preserve MOV samples");
    auto *context = avformat_alloc_context();
    if (!context) throw std::bad_alloc();
    // Preserve original container samples.
    context->flags |= AVFMT_FLAG_NOPARSE | AVFMT_FLAG_NOFILLIN;
    const int status = avformat_open_input(&context, filename.c_str(), nullptr, &options.entries);
    InputContext input;
    input.format.reset(context);
    av_check(status, "open input");
    if (is_matroska(*input)) input.timing = std::make_unique<MatroskaTiming>(*input);
    return input;
}

bool supported_audio(const AVCodecParameters &codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO &&
           (codec.codec_id == AV_CODEC_ID_EAC3 || codec.codec_id == AV_CODEC_ID_AC3);
}

InputFile::InputFile(const fs::path &path, std::optional<unsigned> stream_index, PacketCodec format)
    : InputFile(open_input(path, format.ignore_editlist), stream_index, std::move(format)) {}

InputFile::InputFile(InputContext input, std::optional<unsigned> stream_index, PacketCodec format)
    : context_(std::move(input)), count_packet_samples_(std::move(format.sample_count)) {
    if (stream_index) {
        if (*stream_index >= context_->nb_streams)
            throw std::runtime_error("stream index " + std::to_string(*stream_index) + " is not in the input");
        index_ = context_->streams[*stream_index]->index;
        const auto &codec = *stream().codecpar;
        if (codec.codec_type != AVMEDIA_TYPE_AUDIO)
            throw std::runtime_error("stream " + std::to_string(index_) + " is not audio");
        if (!format.supports(codec))
            throw std::runtime_error("unsupported audio codec for stream " + std::to_string(index_) +
                                     ": " + avcodec_get_name(codec.codec_id));
    } else {
        index_ = -1;
        for (unsigned i = 0; i < context_->nb_streams; ++i) {
            const auto &candidate = *context_->streams[i];
            if (!format.supports(*candidate.codecpar)) continue;
            if (index_ >= 0)
                throw std::runtime_error(std::string("multiple ") + format.name + " audio tracks; " +
                                         (count_packet_samples_ ? "" : "list with 'ooa tracks INPUT' and ") +
                                         "select one with --stream N");
            index_ = candidate.index;
        }
        if (index_ < 0) throw std::runtime_error(std::string("no ") + format.name + " audio track");
    }
    const auto *par = stream().codecpar;
    if (av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_ENCRYPTION_INIT_INFO))
        throw std::runtime_error("encrypted audio track");
    if (context_.timing) delay_ns_ = context_.timing->select(index_);
    // Selection is final. Matroska can now skip the other tracks
    // before interpreting their Block lacing and padding.
    for (unsigned i = 0; i < context_->nb_streams; ++i)
        if (context_->streams[i]->index != index_) context_->streams[i]->discard = AVDISCARD_ALL;
}

bool InputFile::read_demuxed(AVPacket *packet) {
    if (context_.native) return context_.native->read(packet);
    auto *timing = context_.timing.get();
    if (timing) timing->prepare();
    for (;;) {
        av_packet_unref(packet);
        const int status = av_read_frame(context_.format.get(), packet);
        if (status == AVERROR_EOF) {
            av_check(context_->pb->error, "read input");
            if (timing) timing->check(nullptr);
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
        if (status < 0) {
            const auto pos = avio_tell(context_->pb);
            throw InputError(status == AVERROR_INVALIDDATA ? OOA_CORRUPT : OOA_IO_ERROR, "demux", file_position(pos),
                             "demux packet near byte " + std::to_string(pos) + ": " + av_message(status));
        }
        if (packet->stream_index != index_) continue;
        if (av_packet_get_side_data(packet, AV_PKT_DATA_ENCRYPTION_INFO, nullptr))
            throw InputError(OOA_UNSUPPORTED, "demux", file_position(packet->pos), "encrypted audio packet");
        if (packet->flags & AV_PKT_FLAG_CORRUPT)
            throw InputError(OOA_CORRUPT, "demux", file_position(packet->pos), "demuxer flagged corrupt audio packet");
        if (timing) {
            timing->check(packet);
            // Native Block and track timings replace the per-lace packet trim.
            av_packet_side_data_remove(packet->side_data, &packet->side_data_elems, AV_PKT_DATA_SKIP_SAMPLES);
        }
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
            throw InputError(OOA_CORRUPT, "framing", frame.byte_offset,
                             "invalid container syncframe at elementary byte " + std::to_string(frame.byte_offset));
        bytes = bytes.subspan(frame.consumed_bytes);
        if (frame.status == ooa::Eac3FramingStatus::need_input) break;
        const auto &header = frame.frame.header;
        if (header.stream_type != ooa::Eac3StreamType::dependent && header.substream_id == 0) {
            auto owner = std::ranges::upper_bound(pending_, frame.byte_offset, {}, &PendingPacket::end);
            const auto rate = static_cast<int>(header.sample_rate_hz);
            if (!owner->samples.first_primary) {
                owner->samples.first_primary = frame.byte_offset - owner->begin;
                owner->samples.rate = rate;
            } else if (owner->samples.rate != rate) {
                owner->samples.rate = -1;
            }
            owner->samples.count += header.sample_count();
        }
        framed_end_ = frame.byte_offset + frame.frame.bytes.size();
    }
}

bool InputFile::queue_packet() {
    if (eof_) return false;
    auto next = make_packet();
    if (!read_demuxed(next.get())) {
        const auto end = framer_.finish();
        if (end.status == ooa::Eac3FramingStatus::error)
            throw InputError(OOA_TRUNCATED, "framing", end.byte_offset,
                             "truncated container syncframe at elementary byte " + std::to_string(end.byte_offset));
        eof_ = true;
        return false;
    }
    const auto begin = packet_end_;
    packet_end_ += static_cast<unsigned>(next->size);
    pending_.push_back({std::move(next), begin, packet_end_, {}});
    if (const auto &timing = context_.timing) {
        pending_.back().laces = timing->laces;
        pending_.back().padding_ns = timing->padding_ns;
    }
    if (!count_packet_samples_) map_samples(*pending_.back().packet);
    return true;
}

const AVPacket *InputFile::peek_block_start() {
    if (ready_ || (pending_.empty() && !queue_packet())) return nullptr;
    return pending_.front().packet.get();
}

void InputFile::apply_block_padding(size_t laces) {
    const auto ns = pending_.front().padding_ns;
    const auto pos = file_position(pending_.front().packet->pos);
    if (!ns) return;
    int rate = 0;
    int64_t total = 0;
    for (size_t i = 0; i < laces; ++i) {
        const auto &lace = pending_[i].samples;
        if (!lace.count) continue;
        if (lace.rate < 0 || (rate && rate != lace.rate))
            throw InputError(OOA_UNSUPPORTED, "demux", pos, "Matroska DiscardPadding across a sample rate change");
        rate = lace.rate;
        total += lace.count;
    }
    if (!rate) throw InputError(OOA_CORRUPT, "demux", pos, "Matroska DiscardPadding without a primary frame");
    // Convert before taking the magnitude: every supported PCM rate is below 1 GHz.
    const auto trim = ooa::time::samples_from_ns(ns, rate);
    if (trim < -total || trim > total)
        throw InputError(OOA_CORRUPT, "demux", pos, "Matroska DiscardPadding exceeds Block sample count");
    int64_t offset = 0;
    for (size_t i = 0; i < laces; ++i) {
        auto &samples = pending_[i].samples;
        samples.block_leading = std::clamp(-trim - offset, int64_t{0}, samples.count);
        offset += samples.count;
        samples.block_trailing = std::clamp(trim - (total - offset), int64_t{0}, samples.count);
    }
}

bool InputFile::read(AVPacket *packet, PacketSamples &samples, bool apply_padding,
                     unsigned frames_per_au, int pcm_rate) {
    if (raw() || (mov() && pending_.empty())) {
        if (!read_demuxed(packet)) return false;
        // The AC-3 family BMFF decoder validates the six-block AU contract.
        samples = {};
        if (mov())
            samples = {count_packet_samples_ ? count_packet_samples_(*packet, pcm_rate, frames_per_au) : 6 * 256, 0, pcm_rate};
        return true;
    }
    if (!ready_) {
        if (pending_.empty() && !queue_packet()) return false;
        const auto count = pending_.front().laces;
        // read_demuxed verifies every declared lace, including premature EOF.
        while (pending_.size() < count) queue_packet();
        if (count_packet_samples_) {
            for (size_t i = 0; i < count; ++i) {
                auto &entry = pending_[i];
                entry.samples = {count_packet_samples_(*entry.packet, pcm_rate, frames_per_au), 0, pcm_rate};
            }
        } else {
            // A split syncframe may need bytes beyond the last packet in this group.
            while (pending_[count - 1].end > framed_end_) queue_packet();
        }
        if (matroska() && apply_padding) apply_block_padding(count);
        ready_ = count;
    }
    auto &first = pending_.front();
    av_packet_unref(packet);
    av_packet_move_ref(packet, first.packet.get());
    samples = first.samples;
    pending_.pop_front();
    --ready_;
    return true;
}
} // namespace cli

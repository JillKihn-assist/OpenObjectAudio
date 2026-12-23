// SPDX-License-Identifier: Apache-2.0
#include "media.hpp"
extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
}
#include <algorithm>
#include <charconv>
#include <cstring>
#include <limits>
#include <random>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace cli {
namespace fs = std::filesystem;
namespace {
constexpr const char *matroska_options[] = {"ooa_export_block_padding", "ooa_strict_demux"};
std::string utf8_path(const fs::path &path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char *>(text.data()), text.size()};
}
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

int64_t matroska_ns(const AVDictionary *metadata, const char *key) {
    const auto *field = av_dict_get(metadata, key, nullptr, 0);
    if (!field) return 0;
    const std::string_view value(field->value);
    int64_t ns;
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, ns);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::runtime_error(std::string("invalid Matroska timing field ") + key);
    return ns;
}
int64_t block_padding_ns(const AVPacket &packet) {
    size_t size = 0;
    const auto *data = av_packet_get_side_data(&packet, AV_PKT_DATA_STRINGS_METADATA, &size);
    if (!data) return 0;
    Dictionary fields;
    av_check(av_packet_unpack_dictionary(data, size, &fields.entries), "read Matroska Block metadata");
    return matroska_ns(fields.entries, "ooa_discard_padding_ns");
}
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
    return std::string_view(context.iformat->name).starts_with("mov,");
}
bool InputFile::mov() const {
    return is_mov(*context_);
}
bool InputFile::matroska() const {
    return is_matroska(*context_);
}
int64_t InputFile::codec_delay_ns() const {
    return matroska_ns(stream().metadata, "ooa_codec_delay_ns");
}

InputContext open_input(const fs::path &path, bool ignore_editlist) {
    if (!fs::is_regular_file(path)) throw std::runtime_error("input must be a local regular file");
    const auto filename = utf8_path(fs::absolute(path));
    Dictionary options;
    for (const char *option : matroska_options)
        av_check(av_dict_set(&options.entries, option, "1", 0), option);
    if (ignore_editlist)
        av_check(av_dict_set(&options.entries, "ignore_editlist", "1", 0), "preserve MOV samples");
    auto *context = avformat_alloc_context();
    if (!context) throw std::bad_alloc();
    // Preserve original container samples. The session frames raw byte chunks.
    context->flags |= AVFMT_FLAG_NOPARSE | AVFMT_FLAG_NOFILLIN;
    const int status = avformat_open_input(&context, filename.c_str(), nullptr, &options.entries);
    InputContext input(context);
    av_check(status, "open input");
    if (is_matroska(*input)) {
        for (const char *option : matroska_options)
            if (av_dict_get(options.entries, option, nullptr, 0))
                throw std::runtime_error(std::string("Matroska demuxer lacks option ") + option);
    }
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
    // Selection is final. Matroska can now skip the other tracks
    // before interpreting their Block lacing and padding.
    for (unsigned i = 0; i < context_->nb_streams; ++i)
        if (context_->streams[i]->index != index_) context_->streams[i]->discard = AVDISCARD_ALL;
}

bool InputFile::read_demuxed(AVPacket *packet) {
    for (;;) {
        av_packet_unref(packet);
        const int status = av_read_frame(context_.get(), packet);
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
    if (!count_packet_samples_) map_samples(*pending_.back().packet);
    return true;
}

const AVPacket *InputFile::peek_block_start() {
    if (ready_ || (pending_.empty() && !queue_packet())) return nullptr;
    return pending_.front().packet.get();
}

void InputFile::apply_block_padding(size_t laces) {
    // The demuxer repeats the BlockGroup field on each lace.
    const auto ns = block_padding_ns(*pending_.front().packet);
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
    const auto trim = av_rescale_rnd(ns, rate, 1'000'000'000, AV_ROUND_NEAR_INF);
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
        size_t count = 1;
        if (matroska()) {
            const auto pos = pending_.front().packet->pos;
            while (count < pending_.size() || queue_packet()) {
                if (pending_[count].packet->pos != pos) break;
                ++count;
            }
        }
        if (count_packet_samples_) {
            // The lookahead packet can start a different programme. Count
            // complete AUs only for the Block being consumed.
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

uint64_t ordered_mask(const std::vector<uint32_t> &roles) {
    // WAVE channels follow increasing 32-bit channel-mask bits. Preserve the
    // host order, and leave the mask unspecified where it cannot encode it.
    uint64_t mask = 0, last = 0;
    for (auto role : roles) {
        uint64_t bit = 0;
        switch (role) {
        case OOA_FRONT_LEFT:
            bit = AV_CH_FRONT_LEFT;
            break;
        case OOA_FRONT_RIGHT:
            bit = AV_CH_FRONT_RIGHT;
            break;
        case OOA_CENTRE:
            bit = AV_CH_FRONT_CENTER;
            break;
        case OOA_LFE:
            bit = AV_CH_LOW_FREQUENCY;
            break;
        case OOA_SIDE_LEFT:
            bit = AV_CH_SIDE_LEFT;
            break;
        case OOA_SIDE_RIGHT:
            bit = AV_CH_SIDE_RIGHT;
            break;
        case OOA_REAR_LEFT:
            bit = AV_CH_BACK_LEFT;
            break;
        case OOA_REAR_RIGHT:
            bit = AV_CH_BACK_RIGHT;
            break;
        case OOA_FRONT_LEFT_OF_CENTRE:
            bit = AV_CH_FRONT_LEFT_OF_CENTER;
            break;
        case OOA_FRONT_RIGHT_OF_CENTRE:
            bit = AV_CH_FRONT_RIGHT_OF_CENTER;
            break;
        case OOA_BACK_CENTRE:
            bit = AV_CH_BACK_CENTER;
            break;
        case OOA_TOP_CENTRE:
            bit = AV_CH_TOP_CENTER;
            break;
        case OOA_TOP_FRONT_LEFT:
            bit = AV_CH_TOP_FRONT_LEFT;
            break;
        case OOA_TOP_FRONT_CENTRE:
            bit = AV_CH_TOP_FRONT_CENTER;
            break;
        case OOA_TOP_FRONT_RIGHT:
            bit = AV_CH_TOP_FRONT_RIGHT;
            break;
        case OOA_TOP_REAR_LEFT:
            bit = AV_CH_TOP_BACK_LEFT;
            break;
        case OOA_TOP_REAR_RIGHT:
            bit = AV_CH_TOP_BACK_RIGHT;
            break;
        default:
            return 0;
        }
        if (bit <= last) return 0;
        last = bit;
        mask |= bit;
    }
    return mask;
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
        av_check(avio_open(&context_->pb, utf8_path(path).c_str(), AVIO_FLAG_WRITE), "open WAVE");
        av_check(avformat_write_header(context_, nullptr), "write WAVE header");
        data_start_ = avio_tell(context_->pb);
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
void WaveFile::position(int64_t sample) {
    // Float WAVE stores each PCM packet verbatim. Keep the encoder PTS
    // monotonic in submission order and seek only in the output file.
    const int stride = channels_ * sizeof(float);
    if (sample < 0 || sample > (INT64_MAX - data_start_) / stride)
        throw std::runtime_error("WAVE edit exceeds file size");
    const auto destination = data_start_ + stride * sample;
    if (avio_seek(context_->pb, destination, SEEK_SET) != destination)
        throw std::runtime_error("cannot position WAVE edit");
}
void WaveFile::silence(int64_t count) {
    // The output is a new regular file. Leave long empty edits sparse,
    // keeping the first and last timestamps for WAVE and RF64 duration.
    static constexpr float zero = 0;
    const std::vector<Plane> planes(channels_, {&zero, 0});
    append(planes, 0, 1);
    if (count == 1) return;
    const int stride = channels_ * sizeof(float);
    const auto current = avio_tell(context_->pb);
    if (count - 2 > (INT64_MAX - current) / stride ||
        avio_skip(context_->pb, (count - 2) * stride) < 0)
        throw std::runtime_error("WAVE silence exceeds file size");
    written_ += count - 2;
    append(planes, 0, 1);
}
void WaveFile::append(std::span<const Plane> planes, uint32_t offset, uint32_t count) {
    if (count == 0) return;
    if (planes.size() != static_cast<size_t>(channels_) || planes.empty() ||
        count > std::numeric_limits<int>::max() / sizeof(float) / planes.size() ||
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
        throw std::runtime_error("output exists: " + utf8_path(final));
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
        auto lock = final.parent_path() / ".";
        lock += final.filename();
        lock += ".ooa-publish";
        if (!fs::create_directory(lock))
            throw std::runtime_error("output has an active publication: " + utf8_path(lock));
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
                                     utf8_path(retained));
        }
        throw;
    }
}
} // namespace cli

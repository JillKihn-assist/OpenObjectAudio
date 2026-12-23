// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "media.hpp"
#include "mp4_edits.hpp"
#include <ooa/ooa.h>
extern "C" {
#include <libavutil/intreadwrite.h>
}
#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace cli {

inline ooa_decoder_config eac3_decoder_config(const InputFile &input, uint64_t epoch, uint32_t programme,
                                             uint32_t intent = OOA_COMPLETE_SCENE) {
    ooa_decoder_config config{};
    config.struct_size = sizeof(config);
    config.epoch = epoch;
    config.intent = intent;
    config.input_mode = input.mov() ? OOA_ACCESS_UNIT : OOA_BYTE_STREAM;
    config.presentation_source_id = programme;
    config.clip_policy = OOA_CLIP_ENCODED_DOWNMIX;
    return config;
}

inline ooa_time media_time(int64_t ticks, AVRational tb) {
    return {ticks, {tb.num, tb.den}, ticks != AV_NOPTS_VALUE, 0};
}

// Cuts stay on the source clock through decoder delay and output frame splitting.
class ContainerCuts {
  public:
    void set(const std::vector<Window> &spans) { spans_.assign(spans.begin(), spans.end()); }
    // A forward reader can retire cuts once PcmSelection owns their delayed output.
    void discard_before(int64_t sample) {
        while (!spans_.empty() && spans_.front().end <= sample) spans_.pop_front();
    }
    int64_t add(const InputFile &input, const AVPacket &packet, const PacketSamples &samples,
                uint64_t &leading, uint64_t &trailing) {
        const auto sample_count = samples.count;
        if (next_ > INT64_MAX - sample_count) throw std::runtime_error("container sample clock overflow");
        const bool matroska = input.matroska();
        if (!matroska) {
            remaining_skip_ = std::max(leading, remaining_skip_);
        } else if (sample_count) {
            // FFmpeg quantizes SKIP_SAMPLES on the track clock. Use the original
            // CodecDelay once, on the same coded PCM clock as DiscardPadding.
            const auto delay_ns = next_ == 0 ? input.codec_delay_ns() : 0;
            if (delay_ns || remaining_skip_) {
                if (samples.rate < 0 || (delay_rate_ && delay_rate_ != samples.rate))
                    throw std::runtime_error("Matroska CodecDelay across a sample rate change");
                if (delay_ns) {
                    delay_rate_ = samples.rate;
                    remaining_skip_ = av_rescale(delay_ns, delay_rate_, 1'000'000'000);
                }
            }
        }
        int64_t begin = std::min<uint64_t>(sample_count, remaining_skip_);
        remaining_skip_ -= begin;
        if (matroska) {
            // CodecDelay advances independently, even where Block padding overlaps it.
            begin = std::max(begin, samples.block_leading);
            leading = begin;
            trailing = std::max<uint64_t>(trailing, samples.block_trailing);
        }
        if (trailing > static_cast<uint64_t>(sample_count))
            throw std::runtime_error("discard padding reaches an earlier container packet");
        int64_t end = sample_count - static_cast<int64_t>(trailing);
        const auto &stream = input.stream();
        const auto rate = stream.codecpar->sample_rate;
        if (input.mov() && rate > 0) {
            const auto delta = [&](int64_t ticks) {
                // Only offsets inside this AU affect its intersection.
                if (ticks <= 0) return int64_t{0};
                if (av_compare_ts(ticks, stream.time_base, sample_count, AVRational{1, rate}) >= 0) return sample_count;
                return av_rescale_q_rnd(ticks, stream.time_base, {1, rate}, AV_ROUND_UP);
            };
            if (packet.duration > 0) end = std::min(end, delta(packet.duration));
            if (stream.start_time != AV_NOPTS_VALUE && packet.pts != AV_NOPTS_VALUE) {
                const auto start = av_sat_sub64(stream.start_time, packet.pts);
                begin = std::max(begin, delta(start));
                if (stream.duration > 0) end = std::min(end, delta(av_sat_add64(start, stream.duration)));
            }
        }
        if (!(packet.flags & AV_PKT_FLAG_DISCARD) && begin < end) {
            if (!spans_.empty() && spans_.back().end == next_ + begin)
                spans_.back().end = next_ + end;
            else
                spans_.push_back({next_ + begin, next_ + end});
        }
        const auto first = next_;
        next_ += sample_count;
        return first;
    }
    template <class F> void intersect(int64_t begin, int64_t end, F visit) const {
        auto it =
            std::lower_bound(spans_.begin(), spans_.end(), begin, [](auto s, auto n) { return s.end <= n; });
        for (; it != spans_.end() && it->begin < end; ++it)
            visit(std::max(begin, it->begin), std::min(end, it->end));
    }

  private:
    std::deque<Window> spans_;
    int64_t next_{};
    uint64_t remaining_skip_{};
    int delay_rate_{};
};

// Prepare the packet once. Its payload stays borrowed until the last push,
// including across reads that stop for a decoded frame or configuration change.
class Eac3Packet {
  public:
    ooa_time pts{}, dts{};
    uint64_t leading{}, trailing{};
    std::optional<int64_t> sample_begin;
    bool file_offset{};

    void prepare(const InputFile &input, const AVPacket &packet, const PacketSamples &samples,
                 ContainerCuts &cuts, uint64_t elementary_offset) {
        const auto &stream = input.stream();
        pts = media_time(packet.pts, stream.time_base);
        dts = media_time(packet.dts, stream.time_base);
        size_t size = 0;
        const auto *skip = av_packet_get_side_data(&packet, AV_PKT_DATA_SKIP_SAMPLES, &size);
        if (skip && size < 10) throw std::runtime_error("truncated packet trim side data");
        leading = skip ? AV_RL32(skip) : 0;
        trailing = skip ? AV_RL32(skip + 4) : 0;
        const auto rate = stream.codecpar->sample_rate;
        // On sequential AC-3/E-AC-3 reads, FFmpeg 9.0.2 MOV injects
        // edit-list leading trim in media ticks. Trailing discard uses PCM samples.
        if (leading && input.mov() && rate > 0)
            leading = av_rescale_q_rnd(leading, stream.time_base, {1, rate}, AV_ROUND_UP);
        sample_begin.reset();
        first_primary_ = samples.first_primary;
        if (!input.raw()) {
            if (!first_primary_ && (pts.valid || dts.valid || leading || trailing))
                throw std::runtime_error("timed container packet has no primary frame start");
            sample_begin = cuts.add(input, packet, samples, leading, trailing);
        }
        file_offset = (input.raw() || input.mov()) && packet.pos >= 0;
        source_ = file_offset ? static_cast<uint64_t>(packet.pos) : elementary_offset;
        bytes_ = {packet.data, static_cast<size_t>(packet.size)};
        offset_ = 0;
    }

    bool done() const { return offset_ == bytes_.size(); }

    ooa_input chunk(uint64_t epoch) const {
        ooa_input in{};
        in.struct_size = sizeof(in);
        in.epoch = epoch;
        in.bytes = bytes_.data() + offset_;
        in.byte_count = bytes_.size() - offset_;
        in.offset_known = 1;
        in.source_byte_offset = source_ + offset_;
        // The packet may start with the suffix of a preceding syncframe.
        if (first_primary_ && offset_ < *first_primary_)
            in.byte_count = *first_primary_ - offset_;
        if (first_primary_ == offset_) {
            in.pts = pts;
            in.dts = dts;
        }
        return in;
    }

    void advance(const ooa_input &in, uint64_t consumed, ooa_status status) {
        if (consumed > in.byte_count || (!consumed && status != OOA_NEED_OUTPUT))
            throw std::runtime_error("decoder consumed invalid byte count");
        offset_ += consumed;
    }

  private:
    std::span<const uint8_t> bytes_;
    std::optional<uint64_t> first_primary_;
    uint64_t source_{}, offset_{};
};

// Cuts select source samples. A delayed renderer can deliver them in a
// later block or the drain, whose extra decay lies outside the selection.
class PcmSelection {
  public:
    void select(const ContainerCuts &cuts, bool raw, int64_t start, uint32_t count, ooa_range valid) {
        const auto keep = [&](int64_t begin, int64_t end) {
            if (begin < end) pending_.push_back({begin, end});
        };
        if (raw)
            keep(start, start + count);
        else
            cuts.intersect(start + (valid.begin_known ? valid.begin : 0),
                           start + (valid.end_known ? valid.end : count), keep);
    }

    template <class Write> void deliver(int64_t start, uint32_t count, Write write) {
        while (!pending_.empty() && pending_.front().begin < start + count) {
            auto &span = pending_.front();
            if (span.begin < start) throw std::runtime_error("renderer skipped requested source samples");
            const auto end = std::min(span.end, start + count);
            write(span.begin, static_cast<uint32_t>(span.begin - start), static_cast<uint32_t>(end - span.begin));
            span.begin = end;
            if (span.begin == span.end) pending_.pop_front();
        }
    }

    void finish() const {
        if (!pending_.empty()) throw std::runtime_error("renderer ended before the requested source samples");
    }

  private:
    std::deque<Window> pending_;
};

class RenderBuffer {
  public:
    // Plane views stay valid until the next render, including a drain with audio.
    std::span<const Plane> planes() const { return planes_; }

    template <class Check>
    ooa_render_result render(const ooa_api_v1 &api, ooa_renderer *renderer, const ooa_frame *frame,
                             uint32_t channels, uint32_t count, Check check) {
        rendered_.resize(channels);
        outputs_.resize(channels);
        planes_.resize(channels);
        for (uint32_t i = 0; i < channels; ++i) {
            rendered_[i].resize(count);
            outputs_[i] = rendered_[i].data();
            planes_[i] = {outputs_[i], 1};
        }
        ooa_audio_buffer buffer{};
        buffer.struct_size = sizeof(buffer);
        buffer.channel_count = channels;
        buffer.planes = outputs_.data();
        buffer.frame_capacity = count;
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        const auto status = frame ? api.renderer_process(renderer, frame, &buffer, &result)
                                  : api.renderer_drain_audio(renderer, &buffer, &result);
        if (status != OOA_OK) check(status, frame ? "renderer_process" : "renderer_drain_audio");
        return result;
    }

    template <class Check, class Write>
    void drain(const ooa_api_v1 &api, ooa_renderer *renderer, uint32_t channels, Check check, Write write) {
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        auto status = api.renderer_drain(renderer, &result);
        if (status == OOA_NEED_OUTPUT) {
            write(render(api, renderer, nullptr, channels, result.required_frames, check));
            status = api.renderer_drain(renderer, &result);
        }
        if (status != OOA_END) check(status, "renderer_drain");
    }

  private:
    std::vector<std::vector<float>> rendered_;
    std::vector<float *> outputs_;
    std::vector<Plane> planes_;
};

} // namespace cli

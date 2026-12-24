// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "eac3_timeline.hpp"
#include "../container/reader.hpp"
#include "wave.hpp"
#include <ooa/eac3_stream_framer.hpp>
#include <deque>
#include <optional>
#include <utility>

namespace cli {

// The decoder sees the complete coded track. Edits and Block trims apply
// after reconstruction and rendering, on the primary substream's PCM clock.
class Eac3Track {
    using Codec = ooa::container::Codec;
    using Reader = ooa::container::Reader;
    using Window = ooa::mp4::Window;

    Reader& reader_;
    ooa::container::AudioTrack track_;
    uint32_t movie_timescale_;
    std::size_t packet_{};
    std::vector<uint8_t> bytes_;
    std::optional<ooa::mp4::PcmEdits> edits_;
    std::deque<Window> discard_;

    // Only tracks with DiscardPadding need a framing pass. BlockDuration
    // and lace byte sizes cannot tell us how many PCM samples to trim.
    void matroska(int rate) {
        const auto delay = ooa::time::samples_from_ns(static_cast<int64_t>(track_.codec_delay_ns), rate);
        if (delay) discard_.push_back({0, delay});
        const auto& packets = track_.packets;
        if (std::ranges::none_of(packets, &ooa::container::Packet::discard_padding_ns)) return;

        ooa::Eac3StreamFramer framer;
        std::vector<uint8_t> buffer;
        std::size_t block{};
        uint64_t boundary{};
        int64_t begin{}, end{};
        const auto advance = [&] {
            for (unsigned i = 0; i < packets[block].lace_count; ++i)
                boundary += packets[block + i].size + track_.packet_prefix.size();
        };
        advance();
        for (const auto& packet : packets) {
            reader_.packet(track_, packet, buffer);
            auto bytes = std::span(buffer);
            while (!bytes.empty()) {
                const auto result = framer.push(bytes);
                if (result.status == ooa::Eac3FramingStatus::need_input) break;
                if (result.status != ooa::Eac3FramingStatus::frame_ready)
                    throw std::runtime_error("invalid AC-3 syncframe in Matroska Block");
                bytes = bytes.subspan(result.consumed_bytes);
                const auto& h = result.frame.header;
                if (h.stream_type != ooa::Eac3StreamType::dependent && !h.substream_id)
                    end += h.sample_count();
                // A syncframe belongs to the Block containing its syncword.
                while (result.byte_offset + result.frame.bytes.size() >= boundary) {
                    const auto& first = packets[block];
                    const auto trim = ooa::time::samples_from_ns(first.discard_padding_ns, rate);
                    if (first.discard_padding_ns && begin == end)
                        throw std::runtime_error("Matroska DiscardPadding without a primary frame");
                    if (trim < begin - end || trim > end - begin)
                        throw std::runtime_error("Matroska DiscardPadding exceeds Block sample count");
                    if (trim > 0) discard_.push_back({end - trim, end});
                    if (trim < 0) discard_.push_back({begin, begin - trim});
                    begin = end;
                    block += first.lace_count;
                    if (block == packets.size()) return;
                    advance();
                }
            }
        }
        throw std::runtime_error("truncated AC-3 syncframe in Matroska Block");
    }

public:
    Eac3Track(Reader& reader, std::optional<uint32_t> index)
        : reader_(reader), track_(std::move(reader.select(index, {Codec::ac3, Codec::eac3}))),
          movie_timescale_(reader.file->movie_timescale) {
        reader.file.reset();
    }

    bool is_movie() const { return movie_timescale_ != 0; }

    std::span<const uint8_t> next() {
        if (packet_ == track_.packets.size()) return {};
        reader_.packet(track_, track_.packets[packet_++], bytes_);
        return bytes_;
    }

    void prepare(WaveFile& wave, unsigned rate) {
        if (!is_movie()) return matroska(static_cast<int>(rate));
        if (rate != track_.sample_rate)
            throw std::runtime_error("MP4 sample rate disagrees with AC-3 metadata");
        auto plan = eac3_timeline(track_, movie_timescale_);
        plan.visit([](int64_t, Window) {}, [&](int64_t at, int64_t count) {
            wave.position(at);
            wave.silence(count);
        });
        edits_.emplace(std::move(plan));
    }

    void write(WaveFile& wave, std::span<const Plane> planes, int64_t start, uint32_t offset, uint32_t count) {
        if (edits_) {
            edits_->write(count, [&](int64_t destination, int64_t skip, int64_t length) {
                if (!track_.edits.empty()) wave.position(destination);
                wave.append(planes, offset + static_cast<uint32_t>(skip), static_cast<uint32_t>(length));
            });
            return;
        }
        // Leading Block padding and CodecDelay may overlap. Advance on
        // the original clock through their union, even across many laces.
        const auto end = start + count;
        auto cursor = start;
        const auto keep = [&](int64_t to) {
            if (to > cursor) wave.append(planes, offset + static_cast<uint32_t>(cursor - start),
                                        static_cast<uint32_t>(to - cursor));
        };
        while (!discard_.empty() && discard_.front().begin < end) {
            const auto cut = discard_.front();
            keep(cut.begin);
            if (cut.end >= end) return;
            cursor = std::max(cursor, cut.end);
            discard_.pop_front();
        }
        keep(end);
    }

    void finish(const WaveFile& wave) const {
        if (edits_ && edits_->finish() != wave.samples())
            throw std::runtime_error("incomplete AC-3 movie timeline");
    }
};

} // namespace cli

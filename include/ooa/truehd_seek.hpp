// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ooa {

// Host-side adapter over the ABI 1.7 worker. Feed an immutable, demuxed
// FBA stream once and read ranges on its already decoded PCM clock.
// The caller owns byte storage and applies any edits on the container clock.
class TruehdSeekIndex {
    using Reader = std::unique_ptr<ooa_truehd_reader, decltype(ooa_api_v1::truehd_destroy)>;
    struct Checkpoint {
        std::uint64_t frame, byte;
        Reader reader;
    };

public:
    struct Cost {
        std::uint64_t preroll_frames, bytes_read;
    };

    explicit TruehdSeekIndex(ooa_truehd_config config, std::uint64_t interval = 24000,
                             std::size_t max_checkpoints = 128)
        : interval_(interval), limit_(max_checkpoints) {
        if (!interval || !max_checkpoints)
            throw std::invalid_argument("expected a positive checkpoint interval and budget");
        check(ooa_get_api(1, 7, sizeof(api_), &api_));
        if (config.layout == OOA_BINAURAL) config.required_flags |= OOA_TRUEHD_CLONEABLE;
        ooa_truehd_reader* worker{};
        check(api_.truehd_create(&config, &worker));
        building_ = Reader(worker, api_.truehd_destroy);
        points_.push_back({0, 0, clone(worker, config.epoch)});
    }

    // Byte zero is the first AU, after any file header. Chunks may
    // split AUs. Each checkpoint pairs the worker with the
    // first byte it has not consumed, even when a chunk contains many AUs.
    void append(std::span<const std::uint8_t> bytes) {
        append(bytes, [](const ooa_truehd_block&) {});
    }

    // A player can deliver sequential PCM on the same pass. Borrowed
    // blocks expire when the visitor returns. Calls are serial.
    template<class Visit>
    void append(std::span<const std::uint8_t> bytes, Visit&& visit) {
        if (!building_) throw std::logic_error("TrueHD index closed");
        while (!bytes.empty()) {
            if (frames_ - points_.back().frame >= interval_ && limit_ > 1) save();
            ooa_truehd_block block{};
            const auto before = bytes.size();
            const auto status = push(building_.get(), bytes, block);
            size_ += before - bytes.size();
            if (status == OOA_NEED_INPUT) continue;
            frames_ += block.frames;
            rate_ = block.sample_rate;
            delay_ = block.delay_samples;
            channels_ = block.channels;
            visit(static_cast<const ooa_truehd_block&>(block));
        }
    }

    void finish() {
        finish([](const ooa_truehd_block&) {});
    }

    // For sequential delivery the visitor receives the entire headphone
    // tail, including the delayed final samples. Indexed reads below
    // compensate for this latency and exclude the subsequent filter decay.
    template<class Visit>
    void finish(Visit&& visit) {
        if (!building_) throw std::logic_error("TrueHD index closed");
        for (;;) {
            ooa_truehd_block block{};
            block.struct_size = sizeof(block);
            const auto status = api_.truehd_finish(building_.get(), &block);
            if (status == OOA_END) break;
            check(status, building_.get());
            visit(static_cast<const ooa_truehd_block&>(block));
        }
        building_.reset();
    }

    // Complete source AUs, including samples still in the filter.
    std::uint64_t decoded_frames() const noexcept { return frames_; }
    // Length available for delay-compensated read().
    std::uint64_t frames() const noexcept {
        return building_ ? frames_ - std::min<std::uint64_t>(frames_, delay_) : frames_;
    }
    std::uint32_t sample_rate() const noexcept { return rate_; }
    std::uint32_t channels() const noexcept { return channels_; }
    std::size_t checkpoints() const noexcept { return points_.size(); }

    // A host can skip an edited-out gap if a later checkpoint lies inside it.
    std::uint64_t checkpoint_frame(std::uint64_t frame) const {
        return locate(frame).frame;
    }

    // read_at(offset, span) fills the entire span or throws. The visitor
    // receives (borrowed AU, first, count). The original source byte, sample
    // clock, roles, slots and metadata still describe the original block.
    // Headphone slices may include the beginning of a filter_tail block.
    // Before finish(), only the decoded prefix is available. The full
    // stream's tail and any pending metadata still require validation.
    template<class ReadAt, class Visit>
    Cost read(std::uint64_t start, std::uint64_t count, std::uint64_t epoch,
              ReadAt&& read_at, Visit&& visit) const {
        const auto& point = locate(start);
        if (!count || count > frames() - start) throw std::out_of_range("range_out_of_bounds");
        auto worker = clone(point.reader.get(), epoch);
        Cost cost{start - point.frame, 0};
        auto skip = cost.preroll_frames + delay_;
        const auto deliver = [&](const ooa_truehd_block& block) {
            const auto first = static_cast<std::uint32_t>(std::min<std::uint64_t>(block.frames, skip));
            skip -= first;
            const auto take = static_cast<std::uint32_t>(std::min<std::uint64_t>(count, block.frames - first));
            if (take) visit(block, first, take);
            count -= take;
        };
        std::array<std::uint8_t, 16384> buffer;
        while (count) {
            const auto offset = point.byte + cost.bytes_read;
            const auto n = std::min<std::uint64_t>(buffer.size(), size_ - offset);
            if (!n) {
                ooa_truehd_block tail{};
                tail.struct_size = sizeof(tail);
                const auto status = api_.truehd_finish(worker.get(), &tail);
                if (status == OOA_END) throw std::runtime_error("short TrueHD replay");
                check(status, worker.get());
                deliver(tail);
                continue;
            }
            auto chunk = std::span(buffer).first(static_cast<std::size_t>(n));
            read_at(offset, chunk);
            cost.bytes_read += n;
            std::span<const std::uint8_t> bytes(chunk);
            while (count && !bytes.empty()) {
                ooa_truehd_block block{};
                if (push(worker.get(), bytes, block) == OOA_NEED_INPUT) break;
                deliver(block);
            }
        }
        return cost;
    }

private:
    ooa_api_v1 api_{};
    Reader building_{nullptr, nullptr};
    std::vector<Checkpoint> points_;
    std::uint64_t interval_, frames_{}, size_{};
    std::size_t limit_;
    std::uint32_t channels_{}, rate_{}, delay_{};

    const Checkpoint& locate(std::uint64_t frame) const {
        if (frame >= frames()) throw std::out_of_range("range_out_of_bounds");
        return *std::prev(std::upper_bound(points_.begin(), points_.end(), frame,
            [](std::uint64_t sample, const Checkpoint& p) { return sample < p.frame; }));
    }

    void check(ooa_status status, const ooa_truehd_reader* reader = nullptr) const {
        if (status == OOA_OK) return;
        ooa_diagnostic d{};
        d.struct_size = sizeof(d);
        if (reader && api_.truehd_diagnostic(reader, &d) == OOA_OK && d.message)
            throw std::runtime_error(std::string(d.message) +
                                     (d.byte_known ? " at elementary byte " + std::to_string(d.source_byte_offset) : ""));
        throw std::runtime_error("TrueHD worker status " + std::to_string(status));
    }

    Reader clone(const ooa_truehd_reader* from, std::uint64_t epoch) const {
        ooa_truehd_reader* copy{};
        check(api_.truehd_clone(from, epoch, &copy));
        return Reader(copy, api_.truehd_destroy);
    }

    void save() {
        // Keep the origin and every other snapshot as the stream grows.
        // An odd budget can make this AU fall short of the new interval.
        if (points_.size() == limit_) {
            // Use the actual spacing after rounding up to AU boundaries.
            interval_ = points_[1].frame * 2;
            std::size_t keep = 1;
            for (std::size_t i = 2; i < limit_; i += 2)
                points_[keep++] = std::move(points_[i]);
            points_.erase(points_.begin() + keep, points_.end());
            if (frames_ - points_.back().frame < interval_) return;
        }
        points_.push_back({frames_, size_, clone(building_.get(), 0)});
    }

    ooa_status push(ooa_truehd_reader* worker, std::span<const std::uint8_t>& bytes,
                    ooa_truehd_block& block) const {
        block.struct_size = sizeof(block);
        std::uint32_t consumed{};
        const auto status = api_.truehd_push(worker, bytes.data(),
            static_cast<std::uint32_t>(std::min<std::size_t>(UINT32_MAX, bytes.size())), &consumed, &block);
        if (status != OOA_NEED_INPUT) check(status, worker);
        bytes = bytes.subspan(consumed);
        return status;
    }
};

} // namespace ooa

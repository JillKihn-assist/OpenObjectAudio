// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "reader_detail.hpp"
#include <ooa/adm_serial.hpp>
#include <algorithm>
#include <deque>

namespace ooa::adm_detail {

// One continuous programme clock. Metadata stays on the output timeline,
// while the raw and encoded windows advance independently ahead of it.
class SerialBuffer {
    struct Snapshot {
        std::uint64_t end{};
        std::optional<CompiledTimeline> timeline;
        std::shared_ptr<const AdmMetadata> metadata;
        SignalBindings bindings;
        std::uint32_t capacity{};
    };
    struct Usage {
        std::size_t bytes{}, items{}, work{};
        void add(const Snapshot& snapshot) {
            if (!snapshot.timeline) return;
            const auto& p = snapshot.timeline->presentation();
            bytes += p.document->axml.size();
            items += p.items.size();
            work += p.work;
        }
        void remove(const Snapshot& snapshot) {
            if (!snapshot.timeline) return;
            const auto& p = snapshot.timeline->presentation();
            bytes -= p.document->axml.size();
            items -= p.items.size();
            work -= p.work;
        }
    };
    std::deque<Snapshot> snapshots_;
    Usage usage_;
    MatrixFir fir_;
    std::uint64_t epoch_, input_, encoded_, output_, lookahead_{};
    std::optional<std::uint64_t> programme_end_;
    std::uint32_t capacity_{}, preview_{};
    bool allocated_{};

    [[noreturn]] static void reject(AdmErrorKind kind, const char* message) {
        throw AdmReaderError({kind, AdmStage::reader, message, {}, {}, {}, {}, {}});
    }

    // Each encoded sample is evaluated once against its own snapshot, even
    // when the right wing crosses many shorter metadata intervals.
    void encode(std::uint64_t end) {
        if (!fir_.has_buses() || encoded_ >= end) return;
        auto it = std::ranges::upper_bound(snapshots_, encoded_, {}, &Snapshot::end);
        while (encoded_ < end) {
            const auto count = static_cast<std::uint32_t>(std::min(end, it->end) - encoded_);
            fir_.encode(*it->metadata, static_cast<std::int64_t>(encoded_), count);
            encoded_ += count;
            ++it;
        }
    }

public:
    SerialBuffer(std::uint64_t epoch, std::uint64_t start)
        : epoch_(epoch), input_(start), encoded_(start), output_(start) {}

    bool empty() const noexcept { return output_ == input_; }

    void append(const AdmSerialOptions& options, const std::optional<CompiledTimeline>& timeline,
                const std::shared_ptr<const AdmMetadata>& metadata, SignalBindings bindings,
                std::uint32_t count, std::uint32_t capacity) {
        Snapshot snapshot{input_ + count, timeline, metadata, std::move(bindings), capacity};
        const auto& limits = options.limits;
        auto next = usage_;
        next.add(snapshot);
        if (next.bytes > limits.max_axml_bytes || next.items > limits.max_compiled_items ||
            next.work > limits.max_binding_work)
            reject(AdmErrorKind::resource_limit, "buffered S-ADM snapshots exceed the metadata budget");
        if (metadata) {
            const bool initial = !capacity_;
            if (initial) programme_end_ = metadata->declared_programme_frames;
            else if (programme_end_ != metadata->declared_programme_frames)
                reject(AdmErrorKind::unsupported, "changing buffered S-ADM programme duration");
            const auto delay = options.matrix_max_delay_samples ? options.matrix_max_delay_samples : options.sample_rate / 4;
            fir_.bind_live(*metadata, timeline->presentation().document->chna, delay, input_, initial);
            if (initial) {
                lookahead_ = fir_.raw.future + fir_.encoded.future;
                capacity_ = fir_.capacity(limits.max_matrix_delay_bytes, std::min(capacity, 4096u));
            }
        } else {
            capacity_ = std::min(capacity, 4096u);
        }
        snapshots_.push_back(std::move(snapshot));
        usage_ = next;
    }

    std::uint32_t write(std::span<const PcmBlock> pcm, std::uint32_t count) {
        const auto space = capacity_ + lookahead_ - (input_ - output_);
        const auto accepted = static_cast<std::uint32_t>(std::min<std::uint64_t>(space, count));
        if (accepted) {
            // The preceding clock has released its windows by the first
            // write. A discontinuity never doubles the negotiated PCM budget.
            if (!allocated_) {
                fir_.allocate(capacity_);
                allocated_ = true;
            }
            fir_.push(pcm, input_, accepted);
            input_ += accepted;
        }
        return accepted;
    }

    AdmSerialOutput pull(std::uint32_t maximum, std::uint32_t rate, bool sealed, const MatrixHistory& history) {
        preview_ = 0;
        const auto wait = sealed ? 0 : lookahead_;
        if (input_ - output_ <= wait) return {};
        const auto& front = snapshots_.front();
        auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            std::min({maximum, capacity_, front.capacity}), std::min(input_ - wait, front.end) - output_));
        const auto start = static_cast<std::int64_t>(output_);
        SceneFrameData data;
        if (front.timeline && output_ < front.metadata->readable_frames) {
            const auto limit = std::min(input_, programme_end_.value_or(input_));
            fir_.set_end(limit);
            count = static_cast<std::uint32_t>(std::min<std::uint64_t>(count, front.metadata->readable_frames - output_));
            auto plan = front.timeline->plan_frame(start, count);
            count = plan.sample_count;
            data.elements = std::move(plan.elements);
            encode(std::min(limit, output_ + count + fir_.encoded.future));
        }
        data.info = {epoch_, rate, start, count, {}};
        if (!data.elements.empty()) read_planes(data, front.bindings, *front.metadata, {}, history, &fir_);
        auto result = SceneFrame::create(data);
        if (!result) reject(AdmErrorKind::invalid_data, "invalid buffered S-ADM frame");
        preview_ = count;
        return {std::move(result.frame), front.metadata};
    }

    void commit() noexcept {
        if (!preview_) return;
        output_ += preview_;
        preview_ = 0;
        if (output_ == snapshots_.front().end) {
            usage_.remove(snapshots_.front());
            snapshots_.pop_front();
        }
    }
};

} // namespace ooa::adm_detail

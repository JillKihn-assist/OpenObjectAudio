// SPDX-License-Identifier: Apache-2.0
#include "matrix_pcm.hpp"
#include "timeline.hpp"
#include "../sample_interpolation.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace ooa::adm_detail {
namespace {
[[noreturn]] void reject(AdmErrorKind kind, const char* message) {
    throw AdmReaderError({kind, AdmStage::reader, message, {}, {}, {}, {}, {}});
}

struct Input {
    const float* data;
    std::size_t stride;
    float operator[](std::size_t i) const noexcept { return data[i * stride]; }
};

Input channel(std::span<const PcmBlock> inputs, std::uint32_t track) {
    const auto it = std::ranges::lower_bound(inputs, track, {}, [](const PcmBlock& pcm) {
        return pcm.offset + pcm.channels;
    });
    return {it->samples + (track - it->offset - 1), it->channels};
}
} // namespace

void include_delays(DelayPlan& plan, const AdmMetadata& metadata) {
    for (const auto& row : metadata.elements) {
        for (const auto& term : row.matrix_terms) {
            if (!term.physical_track || !term.delay_samples) continue;
            auto& source = plan[{*term.uid, term.channel_id}];
            source.track = *term.physical_track;
            source.delay = std::max(source.delay, term.delay_samples);
        }
    }
}

float MatrixHistory::Line::before(std::size_t age, std::uint64_t heard) const noexcept {
    if (age > heard) return 0.f;
    return ring[(cursor + ring.size() - age) % ring.size()];
}

void MatrixHistory::prepare(const DelayPlan& plan, std::size_t budget, bool live) {
    // Only the longest delay on each source needs storage. Changing its
    // physical track across live snapshots leaves the input history intact.
    std::size_t available = budget / sizeof(float) / (live ? 2 : 1);
    for (const auto& [uid, request] : plan) {
        if (request.delay > available)
            reject(AdmErrorKind::resource_limit, "matrix delay exceeds the history budget");
        available -= static_cast<std::size_t>(request.delay);
    }
    std::erase_if(lines_, [&](const auto& item) { return !plan.contains(item.first); });
    depth_ = 0;
    for (const auto& [uid, request] : plan) {
        auto& line = lines_[uid];
        line.track = request.track;
        const auto depth = static_cast<std::size_t>(request.delay);
        depth_ = std::max(depth_, depth);
        if (depth == line.depth) continue;
        std::vector<float> next(depth * (live ? 2 : 1));
        const auto keep = std::min<std::uint64_t>(heard_ - line.first, std::min(depth, line.depth));
        line.first = heard_ - keep;
        for (std::size_t i = 1; i <= keep; ++i) next[depth - i] = line.before(i, heard_);
        line.ring = std::move(next);
        line.depth = depth;
        line.cursor = live ? depth : 0;
    }
}

// Check only the input intervals actually referenced in this frame. A new
// delayed tap starting late enough can use PCM arriving in the same frame.
void MatrixHistory::check_live(const CompiledTimeline& timeline, std::int64_t start, std::int64_t end) const {
    if (lines_.empty() || !heard_) return;
    const auto& input = timeline.presentation();
    end = std::min(end, static_cast<std::int64_t>(input.readable_frames));
    const auto check = [&](const BoundItem& item, std::span<const AdmMatrixTerm> terms,
                           std::int64_t begin, std::int64_t stop) {
        if (stop <= begin) return;
        for (const auto& t : terms) {
            if (!t.physical_track || !t.delay_samples) continue;
            const auto& line = lines_.at({*t.uid, t.channel_id});
            // Input before this epoch is silence. Only the interval from
            // the epoch start to the oldest retained sample is unavailable.
            const auto available = heard_ - line.first;
            const auto delay = t.delay_samples;
            if (!line.first || delay <= available + (begin - start) || delay >= heard_ + (stop - start)) continue;
            const auto from = delay > heard_ ? start + static_cast<std::int64_t>(delay - heard_) : begin;
            const auto to = std::min<std::uint64_t>(stop - start, delay - available);
            if (timeline.has_active_samples(item, std::max(begin, from), start + static_cast<std::int64_t>(to)))
                reject(AdmErrorKind::unsupported, "matrix delay needs discarded live samples");
        }
    };
    for (const auto& item : input.items) {
        if (item.matrix_terms.empty()) continue;
        if (item.matrix_blocks.empty()) {
            check(item, item.matrix_terms, start, end);
        } else {
            for (const auto& b : item.matrix_blocks)
                check(item, std::span(item.matrix_terms).subspan(b.first_term, b.term_count),
                      std::max(start, b.gain.begin_sample), std::min(end, b.end_sample));
        }
    }
}

void MatrixHistory::clear() noexcept {
    heard_ = 0;
    lines_.clear();
    depth_ = 0;
}

void MatrixHistory::rewind() noexcept {
    heard_ = 0;
    for (auto& [uid, line] : lines_) line.first = line.cursor = 0;
}

void MatrixHistory::append(std::span<const PcmBlock> inputs, std::uint32_t count) {
    // Validate the entire input before advancing any lane. The host can
    // retry after a bad sample even if its contribution would occur later.
    for (const auto& [uid, line] : lines_) {
        const auto src = channel(inputs, line.track);
        for (std::size_t i = 0; i < count; ++i)
            if (!std::isfinite(src[i])) reject(AdmErrorKind::invalid_data, "nonfinite delayed matrix input");
    }
    heard_ += count;
    for (auto& [uid, line] : lines_) {
        line.previous = line.cursor;
        const auto src = channel(inputs, line.track);
        for (std::size_t i = count - std::min<std::size_t>(count, line.depth); i < count; ++i) {
            line.ring[line.cursor++] = src[i];
            if (line.cursor == line.ring.size()) line.cursor = 0;
        }
    }
}

void MatrixHistory::undo(std::uint32_t count) noexcept {
    heard_ -= count;
    for (auto& [uid, line] : lines_) line.cursor = line.previous;
}

void MatrixHistory::mix(std::span<float> samples, std::int64_t start, const AdmElementSource& source,
                        std::span<const PcmBlock> inputs) const {
    struct Tap {
        Input input;
        const Line* history;
        const AdmMatrixTerm* term;
    };
    std::vector<Tap> row;
    const auto render = [&](std::size_t from, std::size_t to, std::span<const AdmMatrixTerm> terms,
                            const AdmGainRamp* ramp) {
        row.clear();
        for (const auto& t : terms) {
            if (!t.physical_track) continue;
            row.push_back({channel(inputs, *t.physical_track), t.delay_samples ? &lines_.at({*t.uid, t.channel_id}) : nullptr, &t});
        }
        for (auto i = from; i < to; ++i) {
            const auto sample = start + static_cast<std::int64_t>(i);
            const bool interpolating = ramp && sample < ramp->end_sample;
            // Form the smaller weight directly. Near a fractional endpoint
            // the complementary weight may already round to unity.
            const auto [a, b] = interpolating ? detail::adm_ramp_distances(*ramp, sample)
                                              : detail::AdmRampDistances{1., 0.};
            const auto w = std::min(a, b) / (a + b);
            const auto gain_at = [&](double first, double last) {
                return a <= b ? std::lerp(first, last, w) : std::lerp(last, first, w);
            };
            double sum = 0;
            for (const auto& tap : row) {
                const auto& term = *tap.term;
                const auto d = static_cast<std::size_t>(term.delay_samples);
                const auto pcm = i < d ? tap.history->before(d - i, heard_) : tap.input[i - d];
                const auto gain = interpolating
                    ? gain_at(term.start_coefficient_gain, term.coefficient_gain) : term.gain;
                sum += gain * pcm;
            }
            // Both gains interpolate independently, so interpolating their
            // product would change the signal between the endpoints.
            if (interpolating) sum *= gain_at(ramp->first, ramp->last);
            if (!std::isfinite(sum) || std::abs(sum) > std::numeric_limits<float>::max())
                reject(AdmErrorKind::invalid_data, "matrix output exceeds the PCM range");
            samples[i] = static_cast<float>(sum);
        }
    };
    const auto& blocks = source.matrix_blocks;
    if (blocks.empty()) {
        render(0, samples.size(), source.matrix_terms, nullptr);
        return;
    }
    const auto stop = start + static_cast<std::int64_t>(samples.size());
    auto it = std::ranges::upper_bound(blocks, start, {}, &AdmMatrixBlock::end_sample);
    for (; it != blocks.end() && it->gain.begin_sample < stop; ++it) {
        const auto first = std::max(start, it->gain.begin_sample);
        const auto last = std::min(stop, it->end_sample);
        render(static_cast<std::size_t>(first - start), static_cast<std::size_t>(last - start),
               std::span(source.matrix_terms).subspan(it->first_term, it->term_count), &it->gain);
    }
}

SignalBindings index_bindings(const AdmMetadata& metadata) {
    SignalBindings bindings;
    for (std::size_t i = 0; i < metadata.elements.size(); ++i)
        bindings.try_emplace(metadata.elements[i].signal, i);
    return bindings;
}

void read_planes(SceneFrameData& data, const SignalBindings& bindings, const AdmMetadata& metadata,
                 std::span<const PcmBlock> inputs, const MatrixHistory& history) {
    std::set<SignalId> signals;
    for (const auto& element : data.elements) {
        if (const auto* object = std::get_if<MonoObject>(&element.content))
            signals.insert(object->signal);
        else if (const auto* hoa = std::get_if<HoaScene>(&element.content))
            for (const auto& component : hoa->components)
                signals.insert(component.signal);
        else
            signals.insert(std::get<AdmDirectSpeaker>(element.content).signal);
    }
    data.planes.reserve(signals.size());
    for (const auto signal : signals) {
        const auto& source = metadata.elements[bindings.at(signal)];
        auto& samples = data.planes.emplace_back(signal, std::vector<float>(data.info.sample_count)).samples;
        if (source.physical_track) {
            // Direct and pre-applied tracks already contain their output PCM.
            const auto src = channel(inputs, *source.physical_track);
            for (std::size_t i = 0; i < samples.size(); ++i)
                samples[i] = src[i];
        } else if (!source.matrix_terms.empty()) {
            history.mix(samples, data.info.start_sample, source, inputs);
        }
    }
}

} // namespace ooa::adm_detail

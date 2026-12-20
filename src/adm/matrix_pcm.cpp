// SPDX-License-Identifier: Apache-2.0
#include "matrix_pcm.hpp"
#include "timeline.hpp"
#include "xml_arena.hpp"
#include "../sample_interpolation.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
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

using Terms = std::span<const AdmMatrixTerm>;

// Visit the audible intervals on this row's own sample clock. Gaps leave
// the destination unchanged, including gaps within one input of a decoder.
void visit_blocks(const auto& row, std::int64_t start, std::int64_t stop, auto&& visit) {
    const auto& blocks = row.matrix_blocks;
    if (blocks.empty()) {
        visit(start, stop, Terms(row.matrix_terms), nullptr);
        return;
    }
    auto it = std::ranges::upper_bound(blocks, start, {}, &AdmMatrixBlock::end_sample);
    while (it != blocks.end() && it->gain.begin_sample < stop) {
        const auto first = std::max(start, it->gain.begin_sample);
        const auto last = std::min(stop, it->end_sample);
        if (first < last) {
            visit(first, last, Terms(row.matrix_terms).subspan(it->first_term, it->term_count), &it->gain);
            ++it;
        } else {
            // Many sub-sample blocks can have the same ceiling. A repeated
            // decoder tap must not scan all of them for a single sample.
            it = std::ranges::upper_bound(it, blocks.end(), it->end_sample, {}, &AdmMatrixBlock::end_sample);
        }
    }
}

// Outside the ramp the term carries the product of the two target gains.
// During interpolation the coefficient and row gain evolve independently.
struct Gains {
    const AdmGainRamp* ramp;
    bool from_first{};
    double weight{};

    Gains(const AdmGainRamp* block, std::int64_t sample)
        : ramp(block && sample < block->end_sample ? block : nullptr) {
        if (!ramp) return;
        // Form the smaller weight directly. Near a fractional endpoint
        // the complementary weight may already round to unity.
        const auto [a, b] = detail::adm_ramp_distances(*ramp, sample);
        from_first = a <= b;
        weight = std::min(a, b) / (a + b);
    }

    double interpolate(double first, double last) const {
        return from_first ? std::lerp(first, last, weight) : std::lerp(last, first, weight);
    }
    double coefficient(const AdmMatrixTerm& term) const {
        return ramp ? interpolate(term.start_coefficient_gain, term.coefficient_gain) : term.gain;
    }
    double apply(double sum) const {
        return ramp ? sum * interpolate(ramp->first, ramp->last) : sum;
    }
    bool active(const AdmMatrixTerm& term) const {
        return coefficient(term) != 0 && apply(1.) != 0;
    }
};

BusKey bus_key(const auto& row, const auto& objects, const AdmMatrixBus& bus) {
    return {objects.empty() ? std::string{} : objects.back().id, row.pack_path.front(),
            row.pack_instance, *row.matrix_encode_pack_id, bus.channel_id};
}
} // namespace

void include_delays(DelayPlan& plan, const AdmMetadata& metadata) {
    const bool serial = metadata.xml_carrier == AdmXmlCarrier::serial || metadata.xml_carrier == AdmXmlCarrier::sxml;
    const auto include = [&](Terms terms, std::uint64_t decoder_delay) {
        for (const auto& term : terms) {
            const auto delay = decoder_delay + term.delay_samples;
            if (!term.physical_track || !delay) continue;
            auto& source = plan.inputs[{*term.uid, term.channel_id}];
            source.track = *term.physical_track;
            source.delay = std::max(source.delay, delay);
        }
    };
    for (const auto& row : metadata.elements) {
        if (row.matrix_buses.empty()) {
            include(row.matrix_terms, 0);
            continue;
        }
        // The binding checks the combined delay range. Visit each bus once
        // even if many decoder blocks or taps feed from it.
        std::vector<std::uint64_t> delays(row.matrix_buses.size());
        for (const auto& term : row.matrix_terms) {
            auto& delay = delays[*term.bus_index];
            delay = std::max(delay, term.delay_samples);
        }
        for (std::size_t i = 0; i < delays.size(); ++i) {
            const auto& bus = row.matrix_buses[i];
            if (serial) {
                // The encoded value belongs to the snapshot at its own
                // sample time. Its delay cannot move across this stage.
                auto& delay = plan.buses[bus_key(row, row.object_path, bus)];
                delay = std::max(delay, delays[i]);
            }
            include(bus.matrix_terms, serial ? 0 : delays[i]);
        }
    }
}

template<class T>
T MatrixHistory::Line<T>::before(std::size_t age, std::uint64_t heard) const noexcept {
    if (age > heard) return T{};
    // An unavailable input can leave a hole in a dormant bus. Keep it
    // distinct from pre-epoch silence until a decoder needs the sample.
    if (age > heard - first) return std::numeric_limits<T>::quiet_NaN();
    return ring[(cursor + ring.size() - age) % ring.size()];
}

template<class T>
void MatrixHistory::Line<T>::resize(std::size_t size, std::uint64_t heard, bool live) {
    if (size == depth) return;
    std::vector<T> next(size * (live ? 2 : 1));
    const auto keep = std::min<std::uint64_t>(heard - first, std::min(size, depth));
    for (std::size_t i = 1; i <= keep; ++i) next[size - i] = before(i, heard);
    first = heard - keep;
    ring = std::move(next);
    depth = size;
    cursor = live ? size : 0;
}

template<class T>
void MatrixHistory::Line<T>::advance(std::uint32_t count) noexcept {
    previous = cursor;
    cursor = (cursor + std::min<std::size_t>(count, depth)) % ring.size();
}

void MatrixHistory::prepare(const DelayPlan& plan, std::size_t budget, bool live) {
    std::size_t available = budget / (live ? 2 : 1);
    const auto charge = [&](std::uint64_t delay, std::size_t width) {
        if (delay > available / width)
            reject(AdmErrorKind::resource_limit, "matrix delay exceeds the history budget");
        available -= static_cast<std::size_t>(delay) * width;
    };
    for (const auto& [uid, request] : plan.inputs) charge(request.delay, sizeof(float));
    for (const auto& [id, delay] : plan.buses) charge(delay, sizeof(double));

    std::erase_if(lines_, [&](const auto& item) { return !plan.inputs.contains(item.first); });
    std::erase_if(buses_, [&](const auto& item) { return !plan.buses.contains(item.first); });
    std::size_t raw{}, encoded{};
    for (const auto& [uid, request] : plan.inputs) {
        auto& line = lines_[uid];
        line.track = request.track;
        line.resize(static_cast<std::size_t>(request.delay), heard_, live);
        raw = std::max(raw, line.depth);
    }
    for (const auto& [id, delay] : plan.buses) {
        auto depth = static_cast<std::size_t>(delay);
        // A decoder can stop using a bus and resume in a later snapshot.
        // Keep past capacity only from the remainder after all current taps.
        if (const auto old = buses_.find(id); old != buses_.end() && old->second.depth > depth) {
            const auto extra = std::min(old->second.depth - depth, available / sizeof(double));
            available -= extra * sizeof(double);
            depth += extra;
        }
        if (!depth) {
            buses_.erase(id);
            continue;
        }
        buses_[id].resize(depth, heard_, live);
        encoded = std::max(encoded, depth);
    }
    depth_ = raw + encoded;
}

// Check only the input intervals actually referenced in this frame. A new
// delayed tap starting late enough can use PCM arriving in the same frame.
void MatrixHistory::check_live(const CompiledTimeline& timeline, std::int64_t start, std::int64_t end) const {
    if ((lines_.empty() && buses_.empty()) || !heard_) return;
    const auto& input = timeline.presentation();
    end = std::min(end, static_cast<std::int64_t>(input.readable_frames));
    if (end <= start) return;
    for (const auto& item : input.items) {
        if (item.matrix_terms.empty()) continue;
        const auto check = [&](const auto& line, bool holes, std::uint64_t delay, std::int64_t first,
                               std::int64_t last, auto&& active) {
            if (!line.first && !holes) return;
            // Missing samples lie after the epoch origin and before the
            // retained prefix. An encoded lane can also have holes within it.
            const auto available = holes ? 0 : heard_ - line.first;
            if (delay <= available + detail::sample_distance(start, first) ||
                delay >= heard_ + detail::sample_distance(start, last)) return;
            if (delay > heard_) first = std::max(first, start + static_cast<std::int64_t>(delay - heard_));
            last = start + static_cast<std::int64_t>(std::min(detail::sample_distance(start, last), delay - available));
            const auto missing = [&](std::int64_t n) {
                const auto age = static_cast<std::size_t>(delay - detail::sample_distance(start, n));
                return (!holes || !std::isfinite(line.before(age, heard_))) && active(n);
            };
            // Jump across speaker gaps. Zero gains and retained samples
            // can then skip a whole interval before the next speaker query.
            for (auto n = first; n < last;) {
                n = timeline.first_active_sample(item, n, last);
                if (n == last) break;
                if (missing(n)) reject(AdmErrorKind::unsupported, "matrix delay needs discarded live samples");
                do { ++n; } while (n < last && !missing(n));
            }
        };
        const auto raw = [&](std::int64_t from, std::int64_t to, Terms taps, const AdmGainRamp* gain,
                             std::int64_t d, const AdmMatrixTerm* decoder, const AdmGainRamp* ramp) {
            for (const auto& tap : taps) {
                if (!tap.physical_track || !tap.delay_samples) continue;
                const auto& line = lines_.at({*tap.uid, tap.channel_id});
                check(line, false, tap.delay_samples + static_cast<std::uint64_t>(d), from + d, to + d, [&](auto n) {
                    return Gains(gain, n - d).active(tap) && (!decoder || Gains(ramp, n).active(*decoder));
                });
            }
        };
        visit_blocks(item, start, end, [&](auto first, auto last, Terms terms, const AdmGainRamp* ramp) {
            if (item.matrix_buses.empty()) return raw(first, last, terms, ramp, 0, nullptr, nullptr);
            for (const auto& term : terms) {
                const auto& bus = item.matrix_buses[*term.bus_index];
                const auto d = static_cast<std::int64_t>(term.delay_samples);
                if (d) {
                    const auto& line = buses_.at(bus_key(item, item.objects, bus));
                    check(line, line.holes, term.delay_samples, first, last, [&](auto n) {
                        return Gains(ramp, n).active(term);
                    });
                }
                // Only the part encoded during this snapshot can require
                // physical history under its current gains and delays.
                if (last - d <= start) continue;
                visit_blocks(bus, std::max(first - d, start), last - d, [&](auto a, auto b, Terms taps, const AdmGainRamp* gain) {
                    raw(a, b, taps, gain, d, &term, ramp);
                });
            }
        });
    }
}

void MatrixHistory::clear() noexcept {
    heard_ = 0;
    lines_.clear();
    buses_.clear();
    depth_ = 0;
}

void MatrixHistory::rewind() noexcept {
    heard_ = 0;
    for (auto& [uid, line] : lines_) line.first = line.cursor = 0;
    for (auto& [id, line] : buses_) line.first = line.cursor = 0;
}

struct MatrixHistory::Mixer {
    struct Tap {
        Input input;
        const InputLine* history;
        const AdmMatrixTerm* term;
    };
    const MatrixHistory& history;
    std::span<const PcmBlock> inputs;
    std::int64_t start;
    std::vector<Tap> row{};

    void physical(std::int64_t first, std::int64_t last, Terms terms, const AdmGainRamp* ramp, auto&& emit) {
        row.clear();
        for (const auto& t : terms) {
            if (!t.physical_track) continue;
            const bool delayed = first < start || t.delay_samples;
            row.push_back({channel(inputs, *t.physical_track),
                           delayed ? &history.lines_.at({*t.uid, t.channel_id}) : nullptr, &t});
        }
        for (auto sample = first; sample < last; ++sample) {
            const Gains gains(ramp, sample);
            const auto i = sample - start;
            double sum = 0;
            bool missing{};
            for (const auto& tap : row) {
                const auto& term = *tap.term;
                const auto d = static_cast<std::int64_t>(term.delay_samples);
                if (i < d && !gains.active(term)) continue;
                const auto pcm = i < d ? tap.history->before(static_cast<std::size_t>(d - i), history.heard_)
                                       : tap.input[static_cast<std::size_t>(i - d)];
                if (i < d && !std::isfinite(pcm)) {
                    missing = true;
                    continue;
                }
                sum += gains.coefficient(term) * pcm;
            }
            sum = gains.apply(sum);
            if (!std::isfinite(sum)) reject(AdmErrorKind::invalid_data, "nonfinite matrix signal");
            emit(sample, missing ? std::numeric_limits<double>::quiet_NaN() : sum);
        }
    }
};

void MatrixHistory::append(std::span<const PcmBlock> inputs, std::uint32_t count,
                           const AdmMetadata* snapshot, std::int64_t start) {
    // Validate the entire input before advancing any lane. The host can
    // retry after a bad sample even if its contribution would occur later.
    for (const auto& [uid, line] : lines_) {
        const auto src = channel(inputs, line.track);
        for (std::size_t i = 0; i < count; ++i)
            if (!std::isfinite(src[i])) reject(AdmErrorKind::invalid_data, "nonfinite delayed matrix input");
    }
    if (!buses_.empty()) {
        // Compute the retained tail once per bus, before writing the raw
        // samples it can depend on. Live rings leave the old window intact
        // until every bus succeeds and all cursors advance together.
        Mixer mixer{*this, inputs, start};
        for (auto& [id, line] : buses_) line.pending = false;
        const auto end = start + count;
        for (const auto& row : snapshot->elements) {
            for (const auto& bus : row.matrix_buses) {
                auto it = buses_.find(bus_key(row, row.object_path, bus));
                if (it == buses_.end() || it->second.pending) continue;
                auto& line = it->second;
                line.pending = true;
                const auto size = std::min<std::size_t>(count, line.depth);
                const auto first = end - static_cast<std::int64_t>(size);
                for (std::size_t i = 0; i < size; ++i)
                    line.ring[(line.cursor + i) % line.ring.size()] = 0.;
                visit_blocks(bus, first, end, [&](auto a, auto b, Terms taps, const AdmGainRamp* gain) {
                    mixer.physical(a, b, taps, gain, [&](auto n, double pcm) {
                        const auto i = static_cast<std::size_t>(n - first);
                        line.ring[(line.cursor + i) % line.ring.size()] = pcm;
                        line.holes |= !std::isfinite(pcm);
                    });
                });
            }
        }
        for (auto& [id, line] : buses_) line.advance(count);
    }
    for (auto& [uid, line] : lines_) {
        const auto src = channel(inputs, line.track);
        const auto size = std::min<std::size_t>(count, line.depth);
        for (std::size_t i = 0; i < size; ++i)
            line.ring[(line.cursor + i) % line.ring.size()] = src[count - size + i];
        line.advance(count);
    }
    heard_ += count;
}

void MatrixHistory::undo(std::uint32_t count) noexcept {
    heard_ -= count;
    for (auto& [uid, line] : lines_) line.cursor = line.previous;
    for (auto& [id, line] : buses_) line.cursor = line.previous;
}

void MatrixHistory::mix(std::span<float> samples, std::int64_t start, const AdmElementSource& source,
                        std::span<const PcmBlock> inputs) const {
    Mixer mixer{*this, inputs, start};
    const auto store = [&](std::int64_t sample, double sum) {
        if (!std::isfinite(sum) || std::abs(sum) > std::numeric_limits<float>::max())
            reject(AdmErrorKind::invalid_data, "matrix output exceeds the PCM range");
        samples[static_cast<std::size_t>(sample - start)] = static_cast<float>(sum);
    };
    const auto stop = start + static_cast<std::int64_t>(samples.size());
    visit_blocks(source, start, stop, [&](auto first, auto last, Terms terms, const AdmGainRamp* ramp) {
        if (source.matrix_buses.empty()) return mixer.physical(first, last, terms, ramp, store);
        // Accumulate in decoder order with bounded scratch. At output n a
        // decoder delay d selects the encoder block and gains at n - d.
        // A serial stream preserves that value under the original encoder.
        while (first < last) {
            std::array<double, 128> sums{};
            const auto end = first + std::min<std::int64_t>(last - first, sums.size());
            for (const auto& term : terms) {
                if (term.delay_samples >= static_cast<std::uint64_t>(end)) continue;
                const auto d = static_cast<std::int64_t>(term.delay_samples);
                const auto& bus = source.matrix_buses[*term.bus_index];
                auto begin = std::max(first, d) - d;
                const auto add = [&](std::int64_t sample, double pcm) {
                    const auto n = sample + d;
                    const Gains gains(ramp, n);
                    if (gains.active(term))
                        sums[static_cast<std::size_t>(n - first)] += gains.coefficient(term) * pcm;
                };
                if (begin < start && !buses_.empty()) {
                    const auto& line = buses_.at(bus_key(source, source.object_path, bus));
                    for (; begin < std::min(start, end - d); ++begin)
                        add(begin, line.before(static_cast<std::size_t>(start - begin), heard_));
                }
                if (begin < end - d)
                    visit_blocks(bus, begin, end - d, [&](auto a, auto b, Terms taps, const AdmGainRamp* gain) {
                        mixer.physical(a, b, taps, gain, add);
                    });
            }
            for (auto n = first; n < end; ++n)
                store(n, Gains(ramp, n).apply(sums[static_cast<std::size_t>(n - first)]));
            first = end;
        }
    });
}

static std::uint32_t fir_radius(std::uint32_t rate) {
    return static_cast<std::uint32_t>(2 * ((3ULL * rate + 79) / 80));
}

void MatrixFir::bind_live(const AdmMetadata& metadata, std::span<const ChnaEntry> rows,
                          std::uint32_t max_delay, std::uint64_t start, bool initial) {
    // A later snapshot can activate a previously unused input. Retain
    // the negotiated history of each UID from the first write.
    if (initial) {
        origin_ = start;
        radius_ = fir_radius(metadata.sample_rate);
        raw = {std::uint64_t(max_delay) + radius_ - 1, radius_ - 1};
        tracks_.resize(rows.size());
    } else if (rows.size() != tracks_.size()) {
        reject(AdmErrorKind::unsupported, "changing buffered S-ADM track identities");
    }
    for (const auto& row : rows) {
        const auto id = canonical_adm_id("audioTrackUID", row.uid, {});
        if (initial) {
            const auto slot = static_cast<std::uint32_t>(uid_slots_.size());
            uid_slots_.emplace(id, slot);
            inputs_[slot].past = raw.past;
        }
        const auto it = uid_slots_.find(id);
        if (it == uid_slots_.end())
            reject(AdmErrorKind::unsupported, "changing buffered S-ADM track identities");
        tracks_[it->second] = row.track_index;
    }
    const auto check = [max_delay](const auto& terms) {
        for (const auto& term : terms)
            if ((term.physical_track || term.bus_index) && term.delay_samples > max_delay)
                reject(AdmErrorKind::resource_limit, "Matrix delay exceeds the live delay limit");
    };
    for (const auto& row : metadata.elements) {
        check(row.matrix_terms);
        for (const auto& bus : row.matrix_buses) {
            check(bus.matrix_terms);
            if (initial) {
                encoded = raw;
                buses_[bus_key(row, row.object_path, bus)].past = encoded.past;
            }
        }
    }
}

void MatrixFir::include(const AdmMetadata& metadata) {
    // Even a bus currently unused by the decoder can provide a future
    // filter's left wing. Collect all source identities during the file scan.
    auto include_tap = [&](auto& window, Reach& reach, const AdmMatrixTerm& tap) {
        std::uint64_t wing{};
        if (tap.phase_degrees != 0) {
            radius_ = fir_radius(metadata.sample_rate);
            wing = radius_ - 1; // Last nonzero tap is odd.
        }
        if (tap.delay_samples > std::numeric_limits<std::uint64_t>::max() - wing)
            reject(AdmErrorKind::resource_limit, "Matrix phase history exceeds the sample counter");
        window.past = std::max(window.past, tap.delay_samples + wing);
        reach.past = std::max(reach.past, window.past);
        if (wing > tap.delay_samples)
            reach.future = std::max(reach.future, wing - tap.delay_samples);
    };
    auto physical = [&](const AdmMatrixTerm& tap) {
        if (tap.physical_track) include_tap(inputs_[*tap.physical_track], raw, tap);
    };
    for (const auto& row : metadata.elements) {
        // Keep direct tracks in the same read window so the file cursor
        // never has to go back to the output time to deliver their PCM.
        if (row.physical_track) inputs_.try_emplace(*row.physical_track);
        for (const auto& term : row.matrix_terms) {
            if (term.bus_index) {
                const auto& bus = row.matrix_buses[*term.bus_index];
                include_tap(buses_[bus_key(row, row.object_path, bus)], encoded, term);
            } else physical(term);
        }
        for (const auto& bus : row.matrix_buses)
            for (const auto& term : bus.matrix_terms) physical(term);
    }
}

std::uint32_t MatrixFir::capacity(std::size_t budget, std::uint32_t maximum) const {
    const auto charge = [&](std::uint64_t count, std::size_t width) {
        if (count > budget / width)
            reject(AdmErrorKind::resource_limit, "Matrix phase windows exceed the delay budget");
        budget -= static_cast<std::size_t>(count) * width;
    };
    // All lanes advance together. The raw lanes must also cover the decoder
    // lookahead because a direct output may share an encoder's input.
    const auto ahead = raw.future + encoded.future;
    charge(radius_ / 2, sizeof(double));
    for (const auto& [track, lane] : inputs_) {
        charge(lane.past, sizeof(float));
        charge(ahead, sizeof(float));
    }
    for (const auto& [key, lane] : buses_) {
        charge(lane.past, sizeof(double));
        charge(encoded.future, sizeof(double));
    }
    const auto stride = inputs_.size() * sizeof(float) + buses_.size() * sizeof(double);
    if (!stride) return maximum;
    const auto block = static_cast<std::uint32_t>(std::min<std::size_t>(maximum, budget / stride));
    if (!block) reject(AdmErrorKind::resource_limit, "Matrix phase windows cannot hold one frame");
    return block;
}

void MatrixFir::allocate(std::uint32_t block) {
    const auto ahead = raw.future + encoded.future;
    for (auto& [track, lane] : inputs_) lane.samples.resize(lane.past + ahead + block);
    for (auto& [key, lane] : buses_) lane.samples.resize(lane.past + encoded.future + block);

    // Odd taps of the centred Blackman-windowed Hilbert transformer.
    constexpr auto pi = std::numbers::pi;
    kernel_.resize(radius_ / 2);
    for (std::size_t i = 0; i < kernel_.size(); ++i) {
        const auto k = static_cast<double>(2 * i + 1);
        const auto a = pi * k / radius_;
        kernel_[i] = 2 * (.42 + .5 * std::cos(a) + .08 * std::cos(2 * a)) / (pi * k);
    }
}

void MatrixFir::push(std::span<const PcmBlock> pcm, std::uint64_t start, std::uint32_t count) {
    for (const auto track : tracks_) {
        const auto src = channel(pcm, track);
        for (std::size_t i = 0; i < count; ++i)
            if (!std::isfinite(src[i])) reject(AdmErrorKind::invalid_data, "nonfinite buffered matrix input");
    }
    for (auto& [track, lane] : inputs_) {
        const auto src = channel(pcm, tracks_.empty() ? track : tracks_[track]);
        auto& x = lane.samples;
        auto pos = static_cast<std::size_t>(start % x.size());
        for (std::size_t i = 0; i < count; ++i) {
            x[pos] = src[i];
            if (++pos == x.size()) pos = 0;
        }
    }
}

namespace {
// The caller has already supplied the entire in-file support of the
// transform. Samples outside the programme are zero, with no circular wrap.
double quadrature(const auto& x, std::uint64_t at, std::uint64_t origin, std::uint64_t end,
                  std::span<const double> kernel) noexcept {
    const auto before = std::min<std::uint64_t>((at - origin + 1) / 2, kernel.size());
    const auto after = std::min<std::uint64_t>((end - at) / 2, kernel.size());
    auto left = static_cast<std::size_t>((at + x.size() - 1) % x.size());
    auto right = static_cast<std::size_t>((at + 1) % x.size());
    double q{};
    for (std::size_t i = 0; i < std::max(before, after); ++i) {
        const double a = i < before ? x[left] : 0.;
        const double b = i < after ? x[right] : 0.;
        q += kernel[i] * (a - b);
        left = (left < 2 ? left + x.size() : left) - 2;
        right += 2;
        if (right >= x.size()) right -= x.size();
    }
    return q;
}
} // namespace

void MatrixFir::stage(const auto& row, std::int64_t start, std::uint32_t count,
                      auto&& lookup, auto&& store) const {
    // Apply phase to the delayed input, then apply the instantaneous
    // coefficient. A phase step does not interpolate across block boundaries.
    const auto end = start + count;
    while (start < end) {
        std::array<double, 256> sums{};
        const auto stop = start + std::min<std::int64_t>(end - start, sums.size());
        visit_blocks(row, start, stop, [&](auto first, auto last, Terms terms, const AdmGainRamp* ramp) {
            for (const auto& term : terms) {
                if ((!term.physical_track && !term.bus_index) ||
                    term.delay_samples >= static_cast<std::uint64_t>(last) - origin_)
                    continue;
                const auto& x = lookup(term);
                const auto delay = static_cast<std::int64_t>(term.delay_samples);
                const auto angle = term.phase_degrees * std::numbers::pi / 180.;
                const auto real = std::abs(term.phase_degrees) == 90. ? 0. : std::cos(angle);
                const auto imag = std::sin(angle);
                for (auto n = std::max(first, static_cast<std::int64_t>(origin_) + delay); n < last; ++n) {
                    const auto m = static_cast<std::uint64_t>(n - delay);
                    double value = real * x[m % x.size()];
                    if (imag != 0.) value -= imag * quadrature(x, m, origin_, frames_, kernel_);
                    sums[static_cast<std::size_t>(n - start)] += Gains(ramp, n).coefficient(term) * value;
                }
            }
            for (auto n = first; n < last; ++n) {
                auto& sum = sums[static_cast<std::size_t>(n - start)];
                sum = Gains(ramp, n).apply(sum);
                if (!std::isfinite(sum)) reject(AdmErrorKind::invalid_data, "nonfinite Matrix signal");
            }
        });
        for (auto n = start; n < stop; ++n)
            store(n, sums[static_cast<std::size_t>(n - start)]);
        start = stop;
    }
}

void MatrixFir::encode(const AdmMetadata& snapshot, std::int64_t start, std::uint32_t count) {
    for (auto& [id, lane] : buses_) lane.written = false;
    for (const auto& row : snapshot.elements) {
        for (const auto& bus : row.matrix_buses) {
            auto it = buses_.find(bus_key(row, row.object_path, bus));
            if (it == buses_.end() || it->second.written) continue;
            auto& lane = it->second;
            stage(bus, start, count, [&](const AdmMatrixTerm& t) -> const auto& {
                return input(t);
            }, [&](std::int64_t n, double sum) {
                lane.samples[static_cast<std::uint64_t>(n) % lane.samples.size()] = sum;
            });
            lane.written = true;
        }
    }
}

void MatrixFir::mix(std::span<float> samples, std::int64_t start, const AdmElementSource& source) const {
    if (source.physical_track) {
        const auto& x = input(source);
        const auto offset = static_cast<std::uint64_t>(start) % x.size();
        const auto first = std::min(samples.size(), x.size() - static_cast<std::size_t>(offset));
        std::copy_n(x.data() + offset, first, samples.data());
        std::copy_n(x.data(), samples.size() - first, samples.data() + first);
        return;
    }
    const auto store = [&](std::int64_t n, double sample) {
        if (std::abs(sample) > std::numeric_limits<float>::max())
            reject(AdmErrorKind::invalid_data, "Matrix output exceeds the PCM range");
        samples[static_cast<std::size_t>(n - start)] = static_cast<float>(sample);
    };
    const auto count = static_cast<std::uint32_t>(samples.size());
    if (source.matrix_buses.empty()) {
        stage(source, start, count, [&](const AdmMatrixTerm& t) -> const auto& {
            return input(t);
        }, store);
    } else {
        stage(source, start, count, [&](const AdmMatrixTerm& t) -> const auto& {
            return buses_.at(bus_key(source, source.object_path, source.matrix_buses[*t.bus_index])).samples;
        }, store);
    }
}

SignalBindings index_bindings(const AdmMetadata& metadata) {
    SignalBindings bindings;
    for (std::size_t i = 0; i < metadata.elements.size(); ++i)
        bindings.try_emplace(metadata.elements[i].signal, i);
    return bindings;
}

void read_planes(SceneFrameData& data, const SignalBindings& bindings, const AdmMetadata& metadata,
                 std::span<const PcmBlock> inputs, const MatrixHistory& history, const MatrixFir* fir) {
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
        if (fir) {
            fir->mix(samples, data.info.start_sample, source);
        } else if (source.physical_track) {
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

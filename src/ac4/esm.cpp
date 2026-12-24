// SPDX-License-Identifier: Apache-2.0
#include <ooa/ac4_esm.hpp>

#include "fields.hpp"
#include "presentation.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace ooa {

using namespace std::string_view_literals;

namespace {

constexpr std::int64_t pts_wrap = std::int64_t{1} << 33;
constexpr std::int64_t pts_clock = 90000;

class EmdfBits {
    BitReader bits;

public:
    explicit EmdfBits(std::span<const std::uint8_t> bytes) : bits(bytes) {}

    unsigned read(unsigned width = 1) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated AC-4 EMDF payloads substream"sv;
        return static_cast<unsigned>(value);
    }

    unsigned variable(unsigned width) {
        unsigned value;
        if (!ac4::variable_bits(bits, width, 0, value)) throw "invalid AC-4 EMDF integer extension"sv;
        return value;
    }

    std::optional<unsigned> optional_variable(unsigned width) {
        if (!read()) return std::nullopt;
        return variable(width);
    }

    std::size_t position() const noexcept { return bits.position(); }
    std::size_t remaining() const noexcept { return bits.remaining_bits(); }
};

std::uint64_t fingerprint(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const auto b : bytes) {
        hash ^= b;
        hash *= 0x100000001b3ULL;
    }
    return hash ? hash : 1;
}

// Cross-PID descriptions omit physical indices for external groups.
// A dependent frame on the same PID must keep the actual source too.
bool same_group(const Ac4Group& a, const Ac4Group& b, bool physical = false) {
    if (a.content_classifier != b.content_classifier || a.audio.size() != b.audio.size()) return false;
    if (physical && a.oamd_substream != b.oamd_substream) return false;
    for (std::size_t i = 0; i < a.audio.size(); ++i) {
        auto x = a.audio[i];
        auto y = b.audio[i];
        if (!physical) {
            x.substream_index = y.substream_index = std::nullopt;
            x.hsf_substream = y.hsf_substream = std::nullopt;
        }
        x.independent_mask = y.independent_mask = 0;
        if (x != y) return false;
    }
    return true;
}

bool carried(const Ac4Group& g) {
    return !g.audio.empty() &&
           std::all_of(g.audio.begin(), g.audio.end(), [](const Ac4Audio& a) { return a.substream_index.has_value(); });
}

} // namespace

Ac4EmdfPayloads parse_ac4_emdf_payloads(std::span<const std::uint8_t> substream) try {
    // Part 1 tables 18 and 79. The while condition reads the ID, so the
    // terminating ID 0 carries no configuration or size.
    EmdfBits bits(substream);
    Ac4EmdfPayloads result;
    for (;;) {
        std::uint64_t id = bits.read(5);
        if (id == 31) id += bits.variable(5);
        if (!id) break;
        auto& p = result.payloads.emplace_back();
        p.id = id;
        p.sample_offset = bits.optional_variable(11);
        p.duration = bits.optional_variable(11);
        p.group_id = bits.optional_variable(2);
        if (bits.read()) p.codec_data = static_cast<std::uint8_t>(bits.read(8));
        p.discard_unknown = bits.read();
        if (!p.discard_unknown) {
            if (!p.sample_offset) {
                p.frame_aligned = bits.read() != 0;
                if (*p.frame_aligned) {
                    p.create_duplicate = bits.read();
                    p.remove_duplicate = bits.read();
                }
            }
            if (p.sample_offset || p.frame_aligned.value_or(false)) {
                p.priority = bits.read(5);
                p.proc_allowed = bits.read(2);
            }
        }
        const auto size = bits.variable(8);
        if (size > bits.remaining() / 8) throw "truncated AC-4 EMDF payload"sv;
        p.data_bit = bits.position();
        p.data.reserve(size);
        for (unsigned i = 0; i < size; ++i) p.data.push_back(static_cast<std::uint8_t>(bits.read(8)));
    }
    return result;
} catch (std::string_view error) {
    return {error, {}};
}

Ac4EsmAssembler::Ac4EsmAssembler(Ac4EsmOptions options) : options_(options) {}

std::string_view Ac4EsmAssembler::add_stream(unsigned pid, Ac4EsmRole role) {
    if (started_) return "register AC-4 PIDs before the first push"sv;
    if (options_.window_frames < 1 || options_.window_frames > 64) return "AC-4 reorder window outside 1–64 frames"sv;
    if (pid > 0x1fff) return "PID outside 13 bits"sv;
    if (streams_.size() >= 16) return "more than 16 AC-4 PIDs"sv;
    for (const auto& s : streams_)
        if (s.pid == pid) return "AC-4 PID registered twice"sv;
    if (streams_.empty() && role != Ac4EsmRole::audio) return "register the primary AC-4 audio PID first"sv;
    streams_.push_back({pid, role});
    return {};
}

std::int64_t Ac4EsmAssembler::duration() const noexcept {
    return pts_clock * clock_->frame_rate_den / clock_->frame_rate_num;
}

std::int64_t Ac4EsmAssembler::tolerance() const noexcept {
    return pts_clock * clock_->frame_rate_den / (2 * std::int64_t{clock_->frame_rate_num});
}

std::int64_t Ac4EsmAssembler::unwrap(std::uint64_t pts, std::optional<std::int64_t> reference) const noexcept {
    const auto raw = static_cast<std::int64_t>(pts);
    if (!reference) return raw;
    auto offset = (raw - *reference) % pts_wrap;
    if (offset < 0) offset += pts_wrap;
    if (offset >= pts_wrap / 2) offset -= pts_wrap;
    return *reference + offset;
}

Ac4EsmOutput Ac4EsmAssembler::push(unsigned pid, std::uint64_t pts, std::span<const std::uint8_t> pes,
                                   bool discontinuity) {
    Ac4EsmOutput out;
    const auto it = std::find_if(streams_.begin(), streams_.end(), [&](const Stream& s) { return s.pid == pid; });
    if (it == streams_.end()) return {.error = "unregistered AC-4 PID"sv};
    if (pts >= static_cast<std::uint64_t>(pts_wrap)) return {.error = "PES PTS outside 33 bits"sv};
    const auto stream = static_cast<std::size_t>(it - streams_.begin());
    const auto reference = streams_.front().last_pts ? streams_.front().last_pts : it->last_pts;
    const auto start = unwrap(pts, reference);
    if (pes.empty()) {
        out.events.push_back({Ac4EsmEventKind::invalid, pid, start, "empty AC-4 PES payload"sv});
        return out;
    }

    // D.2.2: the first frame starts the payload. Later frames of the same
    // PES follow at the signalled frame rate from that PTS.
    auto t = start;
    std::uint64_t remainder{};
    unsigned denominator{};
    while (!pes.empty()) {
        auto info = inspect_ac4_frame(pes, true);
        if (info.status != Ac4Status::frame_ready) {
            const auto reason = info.error.empty() ? "truncated AC-4 frame in PES payload"sv : info.error;
            out.events.push_back({Ac4EsmEventKind::invalid, pid, t, reason});
            break;
        }
        const auto& f = info.frame;
        const auto bytes = pes.first(info.consumed_bytes);
        pes = pes.subspan(info.consumed_bytes);
        // Advance from the preceding frame, carrying fractional ticks.
        // A new rate has its own denominator at a splice.
        if (f.frame_rate_num != denominator) {
            denominator = f.frame_rate_num;
            remainder = 0;
        }
        remainder += pts_clock * f.frame_rate_den;
        frame(stream, t, std::move(info), bytes, discontinuity, out);
        discontinuity = false;
        t += static_cast<std::int64_t>(remainder / denominator);
        remainder %= denominator;
        drain(false, out);
    }
    prune(out);
    return out;
}

bool Ac4EsmAssembler::delivered(std::size_t stream, const Frame& frame, Ac4EsmOutput& out) {
    if (!last_emitted_ || frame.pts > *last_emitted_ + tolerance()) return false;
    const auto pid = streams_[stream].pid;
    for (const auto& d : recent_) {
        if (std::llabs(d.pts - frame.pts) <= tolerance() && d.hashes[stream] == frame.hash) {
            out.events.push_back({Ac4EsmEventKind::duplicate, pid, frame.pts, "AC-4 frame already delivered"sv});
            return true;
        }
    }
    out.events.push_back({Ac4EsmEventKind::late, pid, frame.pts, "AC-4 frame after its instant"sv});
    return true;
}

bool Ac4EsmAssembler::matches_segment(std::size_t stream, const Frame& frame, Ac4EsmOutput& out) {
    const auto& f = frame.info.frame;
    const auto pid = streams_[stream].pid;
    if (f.sample_rate != clock_->sample_rate || f.frame_rate_index != clock_->frame_rate_index ||
        f.bitstream_version != clock_->bitstream_version) {
        out.events.push_back({Ac4EsmEventKind::invalid, pid, frame.pts, "mismatched AC-4 frame clock across PIDs"sv});
        return false;
    }
    if (streams_[stream].role == Ac4EsmRole::emdf &&
        std::none_of(frame.info.programs.begin(), frame.info.programs.end(), [](const Ac4Presentation& p) {
            return p.config == 6 && !p.emdf_substreams.empty();
        })) {
        out.events.push_back({Ac4EsmEventKind::invalid, pid, frame.pts, "missing standalone AC-4 EMDF presentation"sv});
        return false;
    }
    if (frame.info.program_id) {
        if (!program_id_) program_id_ = frame.info.program_id;
        if (program_id_ != frame.info.program_id) {
            out.events.push_back({Ac4EsmEventKind::invalid, pid, frame.pts, "mismatched AC-4 program ID across PIDs"sv});
            return false;
        }
    }
    return true;
}

void Ac4EsmAssembler::attach(Slot& slot, std::size_t stream, Frame frame, Ac4EsmOutput& out) {
    // Validate on attachment, including frames that arrived before the
    // primary clock. An unmatched PID must not set the programme ID.
    if (!matches_segment(stream, frame, out)) return;
    auto& held = slot.frames[stream];
    const auto pid = streams_[stream].pid;
    if (frame.conflict) slot.failure = "conflicting AC-4 frames"sv;
    if (!held) {
        held = std::move(frame);
    } else if (held->bytes == frame.bytes) {
        out.events.push_back({Ac4EsmEventKind::duplicate, pid, frame.pts, "AC-4 frame already pending"sv});
    } else {
        out.events.push_back({Ac4EsmEventKind::conflict, pid, frame.pts, "different AC-4 frames for one instant"sv});
        slot.failure = "conflicting AC-4 frames"sv;
    }
}

void Ac4EsmAssembler::frame(std::size_t stream, std::int64_t pts, Ac4Inspection info,
                            std::span<const std::uint8_t> bytes, bool discontinuity, Ac4EsmOutput& out) {
    auto& s = streams_[stream];
    const auto f = info.frame;
    Frame current{pts, fingerprint(bytes), std::move(info), {bytes.begin(), bytes.end()}};
    started_ = true;
    const bool primary = stream == 0;

    if (primary) {
        // Identical retransmissions never start a segment.
        for (auto& slot : pending_)
            if (std::llabs(slot.pts - pts) <= tolerance() && slot.frames[0]->bytes == current.bytes) {
                out.events.push_back({Ac4EsmEventKind::duplicate, s.pid, pts, "AC-4 frame already pending"sv});
                return;
            }
        for (const auto& d : recent_)
            if (d.hashes[0] == current.hash && std::llabs(d.pts - pts) <= tolerance()) {
                out.events.push_back({Ac4EsmEventKind::duplicate, s.pid, pts, "AC-4 frame already delivered"sv});
                return;
            }
        bool jump = !clock_ || discontinuity || f.sequence_counter == 0;
        if (!jump && s.last_pts) {
            const auto span = static_cast<std::int64_t>(options_.window_frames) * duration() + tolerance();
            if (std::llabs(pts - *s.last_pts) > span) {
                // A late frame of the previous segment is not a new jump.
                // Only shortly after the jump, so that a source looping
                // back to an earlier time still starts a segment.
                if (previous_range_ && segment_frames_ <= options_.window_frames &&
                    pts >= previous_range_->first - tolerance() && pts <= previous_range_->last + tolerance()) {
                    out.events.push_back({Ac4EsmEventKind::late, s.pid, pts, "AC-4 frame of a previous segment"sv});
                    return;
                }
                jump = true;
            }
        }
        if (jump) {
            begin_segment(pts, out);
            clock_ = f;
        } else if (delivered(stream, current, out)) {
            return;
        }
    } else if (discontinuity) {
        for (const auto& h : s.held)
            out.events.push_back({Ac4EsmEventKind::stale, s.pid, h.pts, "AC-4 frame before a discontinuity"sv});
        s.held.clear();
        s.awaiting_cut = clock_ && std::none_of(pending_.begin(), pending_.end(), [&](const Slot& slot) {
            return std::llabs(slot.pts - pts) <= tolerance();
        });
    }
    if (!primary && !s.awaiting_cut && delivered(stream, current, out)) return;
    const auto match = std::find_if(pending_.begin(), pending_.end(), [&](const Slot& slot) {
        return !s.awaiting_cut && std::llabs(slot.pts - pts) <= tolerance();
    });
    if (match != pending_.end()) {
        attach(*match, stream, std::move(current), out);
        return;
    }
    if (!primary) {
        s.last_pts = pts;
        // Count instants, not retransmissions, against the reorder window.
        for (auto& h : s.held) {
            if (h.pts != pts) continue;
            if (h.bytes == current.bytes) {
                out.events.push_back({Ac4EsmEventKind::duplicate, s.pid, pts, "AC-4 frame already pending"sv});
            } else {
                h.conflict = true;
                out.events.push_back({Ac4EsmEventKind::conflict, s.pid, pts, "different AC-4 frames for one instant"sv});
            }
            return;
        }
        if (s.held.size() >= options_.window_frames) {
            out.events.push_back({Ac4EsmEventKind::stale, s.pid, s.held.front().pts, "AC-4 frame without a primary frame"sv});
            s.held.pop_front();
        }
        s.held.push_back(std::move(current));
        return;
    }

    if (!matches_segment(stream, current, out)) return;
    s.last_pts = pts;
    const auto tol = tolerance();
    ++segment_frames_;
    if (!segment_range_) segment_range_ = Range{pts, pts};
    segment_range_->first = std::min(segment_range_->first, pts);
    segment_range_->last = std::max(segment_range_->last, pts);
    Slot slot{pts, std::vector<std::optional<Frame>>(streams_.size()), {}};
    slot.frames[0] = std::move(current);
    for (std::size_t k = 1; k < streams_.size(); ++k) {
        if (streams_[k].awaiting_cut) continue;
        auto& held = streams_[k].held;
        for (auto h = held.begin(); h != held.end();) {
            if (std::llabs(h->pts - pts) <= tol) {
                attach(slot, k, std::move(*h), out);
                h = held.erase(h);
            } else {
                ++h;
            }
        }
    }
    const auto at = std::find_if(pending_.begin(), pending_.end(), [&](const Slot& x) { return x.pts > pts; });
    pending_.insert(at, std::move(slot));
}

void Ac4EsmAssembler::begin_segment(std::int64_t pts, Ac4EsmOutput& out) {
    if (clock_) {
        drain(true, out);
        out.events.push_back({Ac4EsmEventKind::discontinuity, streams_.front().pid, pts, "new AC-4 timing segment"sv});
        ++segment_;
    }
    for (auto& s : streams_) {
        if (clock_ && !s.awaiting_cut) {
            for (const auto& h : s.held)
                out.events.push_back({Ac4EsmEventKind::stale, s.pid, h.pts, "AC-4 frame before a discontinuity"sv});
            s.held.clear();
        } else {
            // A PID may already have wrapped while the first primary
            // timestamp still lies on the preceding turn of the clock.
            for (auto& h : s.held)
                h.pts = unwrap(static_cast<std::uint64_t>(h.pts) % pts_wrap, pts);
        }
        s.awaiting_cut = false;
    }
    previous_range_ = segment_range_;
    segment_range_.reset();
    segment_frames_ = 0;
    last_emitted_.reset();
    last_sequence_.reset();
    program_id_.reset();
    recent_.clear();
    roles_.clear();
    presentation_source_.reset();
}

void Ac4EsmAssembler::prune(Ac4EsmOutput& out) {
    if (!clock_) return;
    const auto span = static_cast<std::int64_t>(options_.window_frames) * duration() + tolerance();
    std::optional<std::int64_t> newest = last_emitted_;
    if (!pending_.empty()) newest = std::max(newest.value_or(pending_.back().pts), pending_.back().pts);
    for (std::size_t k = 1; k < streams_.size(); ++k) {
        if (streams_[k].awaiting_cut) continue;
        auto& held = streams_[k].held;
        for (auto h = held.begin(); h != held.end();) {
            const bool behind = last_emitted_ && h->pts <= *last_emitted_ + tolerance();
            const bool far = newest && std::llabs(h->pts - *newest) > span;
            if (behind || far) {
                out.events.push_back({Ac4EsmEventKind::stale, streams_[k].pid, h->pts,
                                      "AC-4 frame without a primary frame"sv});
                h = held.erase(h);
            } else {
                ++h;
            }
        }
    }
}

void Ac4EsmAssembler::drain(bool force, Ac4EsmOutput& out) {
    while (!pending_.empty()) {
        const auto& front = pending_.front();
        const bool complete = std::all_of(front.frames.begin(), front.frames.end(),
                                          [](const auto& f) { return f.has_value(); });
        const bool next = last_emitted_ && std::llabs(front.pts - (*last_emitted_ + duration())) <= tolerance();
        if (!force && pending_.size() <= options_.window_frames && !(complete && next)) break;
        auto slot = std::move(pending_.front());
        pending_.pop_front();
        emit(std::move(slot), out);
        prune(out);
    }
}

void Ac4EsmAssembler::emit(Slot slot, Ac4EsmOutput& out) {
    const auto primary_pid = streams_.front().pid;
    const auto tol = tolerance();
    const auto break_all = [&] {
        roles_.clear();
        presentation_source_.reset();
    };
    bool gap = false;
    if (last_emitted_ && slot.pts - *last_emitted_ > duration() + tol) {
        out.events.push_back({Ac4EsmEventKind::gap, primary_pid, *last_emitted_ + duration(), "missing AC-4 frames"sv});
        break_all();
        gap = true;
    }
    last_emitted_ = slot.pts;
    Delivered record{slot.pts, std::vector<std::uint64_t>(streams_.size())};
    for (std::size_t k = 0; k < streams_.size(); ++k)
        if (slot.frames[k]) record.hashes[k] = slot.frames[k]->hash;
    recent_.push_back(std::move(record));
    while (recent_.size() > options_.window_frames) recent_.pop_front();

    const auto fail = [&](std::optional<unsigned> pid, std::string_view reason) {
        out.events.push_back({Ac4EsmEventKind::gap, pid, slot.pts, reason});
        break_all();
    };
    const auto& main = *slot.frames[0];
    const auto sequence = main.info.frame.sequence_counter;
    // After a splice (0) any nonzero counter may follow (TS 103 190-1 §4.3.3.2.2).
    const bool counted = last_sequence_ && *last_sequence_ != 0;
    const auto expected = counted ? (*last_sequence_ == 1020 ? 1U : *last_sequence_ + 1) : sequence;
    last_sequence_ = sequence;
    if (!gap && sequence && sequence != expected) {
        out.events.push_back({Ac4EsmEventKind::gap, primary_pid, slot.pts, "AC-4 sequence counter skipped"sv});
        break_all();
    }
    if (!slot.failure.empty()) return fail(std::nullopt, slot.failure);

    const auto id = options_.presentation_id;
    const auto selected = ac4::select_presentation(main.info, std::nullopt, id);
    if (!selected.error.empty()) return fail(primary_pid, selected.error);
    const auto& p = main.info.programs[selected.index];
    if (p.groups.empty()) return fail(primary_pid, "unsupported AC-4 presentation without substream groups"sv);
    if (p.rate_fraction != 1) return fail(primary_pid, "unsupported fragmented AC-4 presentation across PIDs"sv);

    // Streams carrying the same presentation (§5.1.2). Matching is by
    // presentation ID; md_compat and the role layout must agree (NOTE 2).
    struct Source {
        std::size_t stream;
        const Ac4Presentation* program;
    };
    std::vector<Source> sources{{0, &p}};
    for (std::size_t k = 1; k < streams_.size(); ++k) {
        if (!slot.frames[k] || streams_[k].role != Ac4EsmRole::audio || !p.multi_pid) continue;
        const auto& info = slot.frames[k]->info;
        const auto other = std::find_if(info.programs.begin(), info.programs.end(),
                                        [&](const Ac4Presentation& q) { return q.id == id && q.version >= 1; });
        if (other == info.programs.end()) continue;
        if (!other->enabled || !other->multi_pid || other->md_compat != p.md_compat ||
            other->groups.size() != p.groups.size() || other->rate_factor != p.rate_factor ||
            other->rate_fraction != p.rate_fraction || other->config != p.config)
            return fail(streams_[k].pid, "mismatched AC-4 presentation across PIDs"sv);
        sources.push_back({k, &*other});
    }

    Ac4EsmUnit unit;
    unit.pts = slot.pts;
    unit.segment = segment_;
    unit.frame = main.info.frame;
    unit.program_id = main.info.program_id;
    unit.presentation = p;
    const auto part = [&](std::size_t stream, unsigned index) {
        const auto& frame = *slot.frames[stream];
        const auto& entry = frame.info.substreams[index];
        Ac4EsmPart result{streams_[stream].pid, index};
        const auto first = frame.bytes.begin() + static_cast<std::ptrdiff_t>(entry.byte_offset);
        result.bytes.assign(first, first + static_cast<std::ptrdiff_t>(entry.byte_count));
        if (entry.audio_offset) {
            result.audio_offset = *entry.audio_offset - entry.byte_offset;
            result.audio_bytes = *entry.audio_bytes;
        }
        return result;
    };

    if (roles_.size() != p.groups.size()) roles_.assign(p.groups.size(), {});
    std::vector<std::vector<bool>> used_audio(streams_.size());
    const auto& reference_groups = main.info.groups;
    for (unsigned role = 0; role < p.groups.size(); ++role) {
        const auto& reference = reference_groups[p.groups[role]];
        std::optional<Source> carrier;
        for (const auto& source : sources) {
            const auto& g = slot.frames[source.stream]->info.groups[source.program->groups[role]];
            if (!same_group(reference, g))
                return fail(streams_[source.stream].pid, "mismatched AC-4 substream group across PIDs"sv);
            if (!carried(g)) continue;
            if (carrier) return fail(streams_[source.stream].pid, "AC-4 substream group carried on several PIDs"sv);
            carrier = source;
        }
        if (!carrier) return fail(std::nullopt, "missing AC-4 substream group"sv);
        const auto& frame = *slot.frames[carrier->stream];
        const auto& g = frame.info.groups[carrier->program->groups[role]];
        auto& group = unit.groups.emplace_back();
        group.role = role;
        group.pid = streams_[carrier->stream].pid;
        group.description = g;
        group.independent = true;
        auto& used = used_audio[carrier->stream];
        if (used.empty()) used.resize(frame.info.substreams.size());
        for (const auto& a : g.audio) {
            for (unsigned j = 0; j < p.rate_factor; ++j) {
                const auto index = *a.substream_index + j;
                if (used[index]) return fail(group.pid, "repeated AC-4 audio in one presentation"sv);
                used[index] = true;
                group.audio.push_back(part(carrier->stream, index));
                group.independent = group.independent && ((a.independent_mask >> j) & 1U);
            }
            if (a.hsf_substream) group.hsf.push_back(part(carrier->stream, *a.hsf_substream));
        }
        if (g.oamd_substream) {
            group.oamd = part(carrier->stream, *g.oamd_substream);
            group.independent = group.independent && g.oamd_independent;
        }
        // Each PID has its own counter. Check in delivery order, since
        // arrival order can differ for every PID.
        auto& state = roles_[role];
        const auto seq = frame.info.frame.sequence_counter;
        if (!group.independent && (state.pid != group.pid || !seq ||
            (state.sequence && seq != state.sequence % 1020 + 1) || !same_group(state.source, g, true))) {
            out.events.push_back({Ac4EsmEventKind::restart, group.pid, slot.pts,
                                  "AC-4 substream group waits for an independent frame"sv});
            break_all();
            return;
        }
        state = {group.pid, seq, g};
    }
    if (p.presentation_substream) unit.presentation_substream = part(0, *p.presentation_substream);
    const bool presentation_independent = !p.presentation_substream || p.independent;
    unit.independent = presentation_independent &&
        std::all_of(unit.groups.begin(), unit.groups.end(), [](const Ac4EsmGroup& g) { return g.independent; });

    if (!presentation_independent && presentation_source_ != p.presentation_substream) {
        out.events.push_back({Ac4EsmEventKind::restart, primary_pid, slot.pts,
                              "AC-4 presentation waits for an independent frame"sv});
        break_all();
        return;
    }
    presentation_source_ = p.presentation_substream;

    // EMDF of this instant only. An absent or invalid substream is
    // reported and never replaced with an earlier one.
    const auto add_emdf = [&](std::size_t stream, const std::vector<unsigned>& indices,
                              std::vector<bool>& seen) {
        for (const auto i : indices) {
            if (seen[i]) continue;
            seen[i] = true;
            auto emdf = Ac4EsmEmdf{part(stream, i), {}};
            auto parsed = parse_ac4_emdf_payloads(emdf.part.bytes);
            if (!parsed.error.empty()) {
                out.events.push_back({Ac4EsmEventKind::invalid, streams_[stream].pid, slot.pts, parsed.error});
                continue;
            }
            emdf.payloads = std::move(parsed.payloads);
            unit.emdf.push_back(std::move(emdf));
        }
    };
    for (std::size_t k = 0; k < streams_.size(); ++k) {
        if (!slot.frames[k]) {
            unit.missing.push_back(streams_[k].pid);
            if (streams_[k].role == Ac4EsmRole::emdf)
                out.events.push_back({Ac4EsmEventKind::missing_emdf, streams_[k].pid, slot.pts,
                                      "AC-4 EMDF PID absent at this instant"sv});
            continue;
        }
        const auto& info = slot.frames[k]->info;
        std::vector<bool> seen(info.substreams.size());
        if (streams_[k].role == Ac4EsmRole::audio) {
            const auto source = std::find_if(sources.begin(), sources.end(),
                                             [&](const Source& x) { return x.stream == k; });
            if (source != sources.end()) add_emdf(k, source->program->emdf_substreams, seen);
            continue;
        }
        for (const auto& q : info.programs)
            if (q.config == 6) add_emdf(k, q.emdf_substreams, seen);
    }
    out.units.push_back(std::move(unit));
}

Ac4EsmOutput Ac4EsmAssembler::finish() {
    Ac4EsmOutput out;
    if (clock_) drain(true, out);
    for (std::size_t k = 1; k < streams_.size(); ++k)
        for (const auto& h : streams_[k].held)
            out.events.push_back({Ac4EsmEventKind::stale, streams_[k].pid, h.pts, "AC-4 frame without a primary frame"sv});
    reset();
    return out;
}

void Ac4EsmAssembler::reset() noexcept {
    for (auto& s : streams_) {
        s.last_pts.reset();
        s.awaiting_cut = false;
        s.held.clear();
    }
    pending_.clear();
    recent_.clear();
    roles_.clear();
    clock_.reset();
    last_emitted_.reset();
    last_sequence_.reset();
    program_id_.reset();
    segment_range_.reset();
    previous_range_.reset();
    segment_frames_ = 0;
    presentation_source_.reset();
    started_ = false;
    segment_ = 0;
}

} // namespace ooa

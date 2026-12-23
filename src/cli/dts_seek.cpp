// SPDX-License-Identifier: Apache-2.0
#include "dts.hpp"
#include "native_options.hpp"
#include "packet_seek_source.hpp"
#include "dts_raw.hpp"
#include <ooa/dts_seek.hpp>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <sstream>

namespace cli {
namespace {

uint64_t number(std::string_view text) {
    uint64_t n{};
    const auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, n);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::invalid_argument("expected a nonnegative integer in --ranges");
    return n;
}

ooa::DtsUhdSeekIndex build_uhd(const ooa_api_v1 &api, std::ifstream &file, const DtsTrack *track,
                               const DtsOptions &options, ooa_render_config config) {
    std::optional<ooa::DtsUhdSeekIndex> index;
    const auto reader = dts_reader_config(api, options, track);
    const auto create = [&](uint32_t rate) {
        config.sample_rate = rate;
        index.emplace(config, reader, options.interval, options.max_checkpoints);
    };
    const auto validate = [&](const ooa_frame_info &frame, const ooa_dts_info &dts) {
        if (track) check_dts_sample(api, *track, frame, dts);
    };
    const auto discard = [](const auto&...) {};
    if (track) {
        const auto &entry = track->entries.front();
        create(entry.sample_rate);
        std::vector<uint8_t> buffer(entry.max_payload);
        for (size_t i = 0; i < track->samples.size(); ++i) {
            const auto packet = read_dts_sample(file, *track, i, buffer);
            index->append(track->samples[i].offset, packet, discard, validate);
        }
    } else {
        DtsRawInput raw(file);
        const auto scan = [&](auto probe, auto directory) {
            for (;;) {
                const auto packet = raw.next([&](auto &framer, auto bytes) {
                    return framer.read_uhd(bytes, probe, directory);
                });
                if (packet.unit.empty()) break;
                if (!index) create(directory.sample_rate);
                index->append(packet.byte_offset, packet.unit);
            }
        };
        if (options.ace) scan(ooa::DtsUhdProbe{}, ooa::DtsUhdFrame{});
        else scan(ooa::DtsUhdDirectoryProbe{}, ooa::DtsUhdDirectory{});
    }
    // A one-sample ACE track delivers its only AU at finish.
    if (index) index->finish(discard, validate);
    if (!index || !index->decoded_frames()) throw std::runtime_error("DTS-UHD input produced no frames");
    return std::move(*index);
}

// A BRANCHPT table entry (its position in Table E.20), or the start or end
// of the selected presentation.
struct BranchEnd {
    std::optional<unsigned> entry;
    bool end{};
};

struct BranchSegment {
    BranchEnd from, to;
    uint64_t line{};
};

std::string branch_line(uint64_t line) { return "--branch-path line " + std::to_string(line); }

BranchEnd branch_end(std::string_view token, uint64_t line) {
    if (token == "start") return {};
    if (token == "end") return {{}, true};
    unsigned entry{};
    const auto stop = token.data() + token.size();
    const auto parsed = std::from_chars(token.data(), stop, entry);
    if (parsed.ec != std::errc{} || parsed.ptr != stop)
        throw std::invalid_argument(branch_line(line) + ": expected start, end or a BRANCHPT entry");
    return {entry};
}

// Each line is FROM TO; text after # is a comment.
std::vector<BranchSegment> read_branch_path(std::istream &in) {
    std::vector<BranchSegment> path;
    uint64_t number = 0;
    for (std::string line; std::getline(in, line);) {
        ++number;
        if (const auto hash = line.find('#'); hash != std::string::npos) line.resize(hash);
        std::istringstream row(line);
        std::string from, to, extra;
        if (!(row >> from)) continue;
        if (!(row >> to) || row >> extra) throw std::invalid_argument(branch_line(number) + ": expected FROM TO");
        path.push_back({branch_end(from, number), branch_end(to, number), number});
    }
    if (in.bad() || path.empty()) throw std::invalid_argument("empty or unreadable branch path");
    return path;
}

// A branch path becomes ordered ranges on the edited timeline. Branch points
// use hd_file_marker's clock: frame x Samples_Per_Frame_At_Max_Fs, which the
// window then shifts by the encoder delay (and any XLL start). Points in the
// leading or trailing trim clamp to the presentation's first or last sample.
struct BranchPlan {
    std::stringstream schedule;
    std::vector<json::object> rows;
    uint64_t jumps{};
};

BranchPlan plan_branches(std::ifstream &source, std::istream &in, const DtsOptions &options, unsigned rate,
                         int64_t origin, uint64_t length) {
    if (!options.hd_file) throw std::logic_error("branch paths require a .dtshd file");
    // The file directory does not retain the branch index. Decoding has left
    // the source at its end, and the reader starts at the file header.
    std::vector<ooa::dts::HdBranchPoint> points;
    source.seekg(0);
    if (!ooa::dts::read_hd_file(source, &points)) throw std::runtime_error("DTS-HD file changed while reading");
    const auto &timing = options.file_presentation();
    BranchPlan plan;
    std::optional<uint64_t> previous;
    for (const auto &segment : read_branch_path(in)) {
        const auto locate = [&](const BranchEnd &end, json::object &row, const char *name) -> uint64_t {
            const std::string frame = std::string(name) + "_frame";
            if (!end.entry) {
                row[name] = end.end ? "end" : "start";
                row[frame] = nullptr;
                return end.end ? length : 0;
            }
            if (*end.entry >= points.size())
                throw std::out_of_range(branch_line(segment.line) + ": no BRANCHPT entry " +
                                        std::to_string(*end.entry));
            const auto &point = points[*end.entry];
            row[name] = *end.entry;
            row[frame] = point.frame;
            const auto at = hd_file_boundary(timing, uint64_t{point.frame} * timing.samples_per_unit, rate) - origin;
            return static_cast<uint64_t>(std::clamp<int64_t>(at, 0, static_cast<int64_t>(length)));
        };
        json::object row{{"segment", plan.rows.size()}};
        const auto begin = locate(segment.from, row, "from");
        const auto end = locate(segment.to, row, "to");
        if (end <= begin) throw std::out_of_range(branch_line(segment.line) + ": branch segment is empty or reversed");
        // A jump leaves the previous segment's end for another position.
        const bool jump = previous && *previous != begin;
        row["jump"] = jump;
        plan.jumps += jump;
        previous = end;
        plan.schedule << begin << ' ' << end - begin << '\n';
        plan.rows.push_back(std::move(row));
    }
    return plan;
}

// The index follows continuous decoder time. Ranges, including repeated
// requests, address the concatenated edits in the sequential WAVE export.
struct Edit {
    uint64_t output, length;
    std::optional<uint64_t> source;
};

template<class Index>
void export_ranges(const Index &index, std::ifstream &source, std::istream &ranges, PacketSeekSource *packets,
                   std::vector<Window> &windows, const DtsTrack *track, const DtsHdInput *hd,
                   const DtsOptions &options, const std::string &target, const std::string &filters,
                   const std::filesystem::path &wave, std::ostream &report,
                   std::optional<unsigned> mix_lookahead = {}, const ooa::mp4::PcmTimeline *movie = nullptr) {
    source.clear();
    int64_t origin = 0; // First edited sample on the presentation's output clock.
    if (options.hd_file) {
        auto cut = hd_file_window(options.file_presentation(), index.sample_rate());
        const auto start = options.xll_start.samples;
        origin = std::max(cut.begin, start);
        windows.push_back({origin - start, cut.end - start});
    } else if (!track && !hd) windows.push_back({0, static_cast<int64_t>(index.frames())});
    std::vector<Edit> edits;
    uint64_t length = 0;
    const auto media = [&](uint64_t at, Window w) {
        const auto frames = static_cast<uint64_t>(w.end - w.begin);
        edits.push_back({at, frames, w.begin});
        length = at + frames;
    };
    if (movie) {
        movie->visit(media, [&](uint64_t at, uint64_t frames) {
            edits.push_back({at, frames, {}});
            length = at + frames;
        });
    } else {
        for (const auto &window : windows) media(length, window);
    }
    std::optional<BranchPlan> branch;
    if (!options.branch_path.empty())
        branch.emplace(plan_branches(source, ranges, options, index.sample_rate(), origin, length));
    std::istream &schedule = branch ? branch->schedule : ranges;

    std::vector<uint32_t> roles;
    json::array speakers;
    for (const auto &s : index.speakers()) {
        roles.push_back(s.role);
        speakers.push_back(speaker(s));
    }
    if (target == "binaural") speakers = {ear(0), ear(1)};
    const auto mask = ordered_mask(roles);
    WaveFile output(wave, index.sample_rate(), index.channels(), mask);
    auto header = dts_input(track, options, index.sample_rate(), hd);
    if (mix_lookahead) header["exss_mix_lookahead_samples"] = *mix_lookahead;
    header["decoded_samples"] = index.decoded_frames();
    header["edited_samples"] = length;
    emit(report, std::move(header));
    json::object segment{{"type", "segment"}, {"rate", index.sample_rate()}, {"channels", index.channels()},
                         {"wave_mask", index.channels() > 2 || index.sample_rate() > 48000 ? mask : 0},
                         {"target", target}, {"render_profile", "scene"}, {"speakers", std::move(speakers)},
                         {"delay_samples", index.delay_samples()}, {"delay_compensated", true}};
    if (target == "binaural") segment["binaural_filters"] = filters;
    if (options.adapt_bed) segment["adapt_bed"] = true;
    emit(report, std::move(segment));
    std::vector<Plane> planes(index.channels());
    const auto write = [&](const ooa_render_result &, std::span<const float> pcm, uint32_t first, uint32_t count) {
        for (uint32_t c = 0; c < planes.size(); ++c) planes[c] = {pcm.data() + c, index.channels()};
        output.append(planes, first, count);
    };
    const auto read = [&](uint64_t offset, std::span<uint8_t> bytes) {
        if (packets) return packets->read_at(offset, bytes);
        source.seekg(static_cast<std::streamoff>(offset));
        if (!source.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            throw std::runtime_error("short DTS seek read at byte " + std::to_string(offset));
    };

    uint64_t requests = 0;
    for (std::string line; std::getline(schedule, line);) {
        std::istringstream row(line);
        std::string start, count, extra;
        if (!(row >> start)) continue;
        if (!(row >> count) || row >> extra) throw std::invalid_argument("expected start and count in --ranges");
        const auto begin = number(start), frames = number(count);
        if (!frames || begin >= length || frames > length - begin) throw std::out_of_range("range_out_of_bounds");
        auto edit = std::prev(std::ranges::upper_bound(edits, begin, {}, &Edit::output));
        std::optional<uint64_t> first;
        uint64_t silence = 0;
        const auto destination = output.samples();
        ++requests;
        typename Index::Cost total{};
        for (auto pos = begin; pos < begin + frames; ++edit) {
            const auto offset = pos - edit->output;
            const auto n = std::min(edit->length - offset, begin + frames - pos);
            pos += n;
            if (!edit->source) {
                output.silence(static_cast<int64_t>(n));
                silence += n;
                continue;
            }
            const auto input = *edit->source + offset;
            if (!first) first = input;
            const auto cost = index.read(input, n, requests, read, write);
            total.preroll_frames += cost.preroll_frames;
            total.bytes_read += cost.bytes_read;
            if constexpr (requires { cost.decoder_preroll_frames; })
                total.decoder_preroll_frames += cost.decoder_preroll_frames;
        }
        json::object result{{"type", "range"}, {"start", begin}, {"count", frames}, {"output_sample", destination},
                         {"checkpoint_frame", first ? json::value(index.checkpoint_frame(*first)) : json::value(nullptr)},
                         {"preroll_frames", total.preroll_frames},
                         {"bytes_read", total.bytes_read}};
        if (movie) result["silence_samples"] = silence;
        if (branch) {
            // The segment's first source sample on the index clock;
            // preroll_frames counts from checkpoint_frame up to it.
            result["source_sample"] = *first;
            for (auto &field : branch->rows.at(requests - 1)) result[field.key()] = field.value();
        }
        if constexpr (requires { total.decoder_preroll_frames; })
            result["decoder_preroll_frames"] = total.decoder_preroll_frames;
        emit(report, std::move(result));
    }
    if (schedule.bad() || !requests) throw std::invalid_argument("empty or unreadable range file");
    output.close();
    json::object end{{"type", "end"}, {"ranges", requests}, {"checkpoints", index.checkpoints()},
                     {"exported_samples", output.samples()}};
    if (branch) end["branch_jumps"] = branch->jumps;
    emit(report, std::move(end));
}
} // namespace

void render_dts_ranges(const ooa_api_v1 &api, DtsHdInput *hd, const std::filesystem::path &input,
                       const DtsTrack *track, uint32_t movie_clock, const DtsOptions &options,
                       const std::string &target, const std::string &filters,
                       const std::filesystem::path &wave, std::ostream &report) {
    std::ifstream schedule(options.branch_path.empty() ? options.ranges_file : options.branch_path);
    std::ifstream source(input, std::ios::binary);
    if (!source || !schedule) throw std::runtime_error("cannot open DTS input, range file or branch path");
    auto config = sized<ooa_render_config>();
    config.profile = OOA_SCENE_PROFILE;
    config.layout = targets.at(target).first;
    if (config.layout == OOA_BINAURAL) config.binaural_filters = filters.c_str();
    options.configure_renderer(config);
    std::vector<Window> windows;
    if (!options.hd) {
        std::optional<ooa::mp4::PcmTimeline> movie;
        if (track) movie.emplace(dts_timeline(*track, movie_clock));
        auto index = build_uhd(api, source, track, options, config);
        return export_ranges(index, source, schedule, nullptr, windows, track, nullptr, options, target, filters,
                             wave, report, {}, movie ? &*movie : nullptr);
    }
    const auto reader = dts_reader_config(api, options);
    std::optional<ooa::DtsHdSeekIndex> index;
    const auto create = [&](uint32_t rate) {
        config.sample_rate = rate;
        index.emplace(config, reader, options.interval, options.max_checkpoints);
    };
    // Native channel beds take their clock from the first AU.
    if (options.hd->kind == DtsHdKind::objects) create(48000);
    std::optional<PacketSeekSource> packets;
    std::optional<unsigned> mix_lookahead;
    const auto delivered = [&](const ooa_frame_info &frame, const ooa_dts_info &dts) {
        if (!mix_lookahead) mix_lookahead = dts_mix_lookahead(api, dts);
        if (options.hd_file) check_hd_file_frame(options.file_presentation(), frame, dts_group_aus(api, dts));
        if (!hd) return;
        hd->deliver(frame, dts_group_aus(api, dts));
        for (auto slice : hd->windows()) {
            // Container windows are absolute. The index starts at the
            // first delivered AU, even when edits cut into that AU.
            slice.begin -= reader.start_sample;
            slice.end -= reader.start_sample;
            if (!windows.empty() && windows.back().end == slice.begin) windows.back().end = slice.end;
            else windows.push_back(slice);
        }
    };
    const auto discard_pcm = [](const auto&...) {};
    auto leading = options.xll_start.units;
    if (hd) {
        if (hd->container().matroska()) packets.emplace(source);
        for (;;) {
            const auto unit = hd->next();
            if (unit.empty()) break;
            if (!index) create(hd->sample_rate());
            if (packets && !hd->packet_offset()) packets->add(hd->container().packet_file_offset(), hd->packet().size());
            if (leading) {
                index->preroll(hd->source_offset(), unit);
                --leading;
                continue;
            }
            hd->queue_current();
            index->append(hd->source_offset(), unit, discard_pcm, delivered);
        }
    } else {
        DtsRawInput raw(source, options.hd_file);
        for (;;) {
            const auto packet = raw.next();
            if (packet.unit.empty()) break;
            if (!index) {
                const auto unit = dts_hd_unit(packet.unit, options.exss_presentation);
                create(unit.needs_core_clock(options.hd->kind)
                           ? first_core_format(input, {}, options.exss_presentation).rate
                           : unit.output_rate(options.hd->kind));
            }
            if (leading) {
                index->preroll(packet.byte_offset, packet.unit);
                --leading;
            } else if (options.hd_file || (options.hd->kind == DtsHdKind::mix && !mix_lookahead))
                index->append(packet.byte_offset, packet.unit, discard_pcm, delivered);
            else index->append(packet.byte_offset, packet.unit);
        }
    }
    if (index) index->finish(discard_pcm, delivered);
    if (!index || !index->decoded_frames()) throw std::runtime_error("DTS-HD input produced no frames");
    export_ranges(*index, source, schedule, packets ? &*packets : nullptr, windows, nullptr, hd, options, target,
                  filters, wave, report, mix_lookahead);
}
} // namespace cli

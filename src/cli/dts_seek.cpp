// SPDX-License-Identifier: Apache-2.0
#include "dts.hpp"
#include "native_options.hpp"
#include "packet_seek_source.hpp"
#include "../dts/framer.hpp"
#include <ooa/dts_seek.hpp>

#include <algorithm>
#include <array>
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

template<class Next, class Visit>
void raw_units(std::ifstream &file, Next next, Visit visit) {
    ooa::dts::Framer framer;
    std::array<uint8_t, 32768> buffer;
    std::span<const uint8_t> bytes;
    for (;;) {
        if (bytes.empty() && !file.eof()) {
            file.read(reinterpret_cast<char *>(buffer.data()), buffer.size());
            if (file.bad() || (file.fail() && !file.eof())) throw std::runtime_error("DTS input read failed");
            bytes = std::span(buffer).first(static_cast<size_t>(file.gcount()));
        }
        const auto packet = next(framer, bytes);
        if (packet.status == ooa::DtsProbeStatus::end) break;
        if (packet.status == ooa::DtsProbeStatus::error)
            throw std::runtime_error(std::string(packet.error) + " at byte " + std::to_string(packet.byte_offset));
        bytes = bytes.subspan(packet.consumed_bytes);
        if (packet.status == ooa::DtsProbeStatus::need_more) continue;
        visit(packet);
    }
}

ooa::DtsUhdSeekIndex build_uhd(const ooa_api_v1 &api, std::ifstream &file, const DtsTrack *track,
                               const DtsOptions &options, ooa_render_config config) {
    std::optional<ooa::DtsUhdSeekIndex> index;
    const auto create = [&](uint32_t rate) {
        config.sample_rate = rate;
        index.emplace(config, options.interval, options.max_checkpoints, options.object_ids,
                      options.source_index, options.scale, options.uhd_presentation, options.new_points,
                      options.bed_order, options.adjustments);
    };
    if (track) {
        const auto &entry = track->entries.front();
        create(entry.sample_rate);
        std::vector<uint8_t> buffer(entry.max_payload);
        for (size_t i = 0; i < track->samples.size(); ++i) {
            const auto packet = read_dts_sample(file, *track, i, buffer);
            index->append(track->samples[i].offset, packet, [](const auto&...) {},
                          [&](const ooa_frame_info &frame, const ooa_dts_info &dts) {
                              check_dts_sample(api, *track, i, frame, dts);
                          });
        }
    } else {
        ooa::DtsUhdDirectoryProbe probe;
        ooa::DtsUhdDirectory directory;
        raw_units(file, [&](auto &framer, auto bytes) { return framer.read_uhd(bytes, probe, directory); },
                  [&](const auto &packet) {
                      if (!index) create(directory.sample_rate);
                      index->append(packet.byte_offset, packet.unit);
                  });
    }
    if (!index || !index->decoded_frames()) throw std::runtime_error("DTS-UHD input produced no frames");
    index->finish();
    return std::move(*index);
}

// The index follows continuous decoder time. Ranges, including repeated
// requests, address the concatenated edits in the sequential WAVE export.
struct Edit {
    uint64_t output, source, length;
};

template<class Index>
void export_ranges(const Index &index, std::ifstream &source, std::ifstream &schedule, PacketSeekSource *packets,
                   std::vector<Window> &windows, const DtsTrack *track, const DtsHdInput *hd,
                   const DtsOptions &options, const std::string &target, const std::string &filters,
                   const std::filesystem::path &wave, std::ostream &report) {
    source.clear();
    if (!track && !hd) windows.push_back({0, static_cast<int64_t>(index.frames())});
    std::vector<Edit> edits;
    uint64_t length = 0;
    for (const auto &window : windows) {
        const auto frames = static_cast<uint64_t>(window.end - window.begin);
        edits.push_back({length, static_cast<uint64_t>(window.begin), frames});
        length += frames;
    }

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
        const auto first = edit->source + (begin - edit->output);
        const auto destination = output.samples();
        ++requests;
        typename Index::Cost total{};
        for (auto pos = begin; pos < begin + frames; ++edit) {
            const auto offset = pos - edit->output;
            const auto n = std::min(edit->length - offset, begin + frames - pos);
            const auto cost = index.read(edit->source + offset, n, requests, read, write);
            total.preroll_frames += cost.preroll_frames;
            total.bytes_read += cost.bytes_read;
            if constexpr (requires { cost.decoder_preroll_frames; })
                total.decoder_preroll_frames += cost.decoder_preroll_frames;
            pos += n;
        }
        json::object result{{"type", "range"}, {"start", begin}, {"count", frames}, {"output_sample", destination},
                         {"checkpoint_frame", index.checkpoint_frame(first)}, {"preroll_frames", total.preroll_frames},
                         {"bytes_read", total.bytes_read}};
        if constexpr (requires { total.decoder_preroll_frames; })
            result["decoder_preroll_frames"] = total.decoder_preroll_frames;
        emit(report, std::move(result));
    }
    if (schedule.bad() || !requests) throw std::invalid_argument("empty or unreadable range file");
    output.close();
    emit(report, {{"type", "end"}, {"ranges", requests}, {"checkpoints", index.checkpoints()},
                  {"exported_samples", output.samples()}});
}
} // namespace

void render_dts_ranges(const ooa_api_v1 &api, DtsHdInput *hd, const std::filesystem::path &input,
                       const DtsTrack *track, uint32_t movie_clock, const DtsOptions &options,
                       const std::string &target, const std::string &filters,
                       const std::filesystem::path &wave, std::ostream &report) {
    std::ifstream schedule(options.ranges_file);
    std::ifstream source(input, std::ios::binary);
    if (!source || !schedule) throw std::runtime_error("cannot open DTS input or range file");
    auto config = sized<ooa_render_config>();
    config.profile = OOA_SCENE_PROFILE;
    config.layout = targets.at(target).first;
    if (config.layout == OOA_BINAURAL) config.binaural_filters = filters.c_str();
    options.configure_renderer(config);
    std::vector<Window> windows;
    if (!options.hd) {
        if (track) windows = dts_windows(*track, movie_clock);
        auto index = build_uhd(api, source, track, options, config);
        return export_ranges(index, source, schedule, nullptr, windows, track, nullptr, options, target, filters,
                             wave, report);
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
    if (hd) {
        if (hd->container().matroska()) packets.emplace(source, true);
        for (;;) {
            const auto unit = hd->next();
            if (unit.empty()) break;
            if (!index) create(hd->sample_rate());
            if (packets && !hd->packet_offset()) packets->add(hd->container().packet_position(), hd->packet());
            if (index->append(hd->source_offset(), unit).sample_count != hd->current_frames())
                throw std::runtime_error("decoded DTS-HD frame disagrees with track clock");
            for (const auto &slice : hd->windows()) {
                if (!windows.empty() && windows.back().end == slice.begin) windows.back().end = slice.end;
                else windows.push_back(slice);
            }
        }
    } else {
        raw_units(source, [](auto &framer, auto bytes) { return bytes.empty() ? framer.finish() : framer.push(bytes); },
                  [&](const auto &packet) {
                      if (!index) create(dts_hd_unit(packet.unit, options.express_presentation).output_rate(options.hd->kind));
                      index->append(packet.byte_offset, packet.unit);
                  });
    }
    if (!index || !index->decoded_frames()) throw std::runtime_error("DTS-HD input produced no frames");
    index->finish();
    export_ranges(*index, source, schedule, packets ? &*packets : nullptr, windows, nullptr, hd, options, target,
                  filters, wave, report);
}
} // namespace cli

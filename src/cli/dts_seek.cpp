// SPDX-License-Identifier: Apache-2.0
#include "dts.hpp"
#include "native_options.hpp"
#include "../dts/framer.hpp"
#include <ooa/dts_uhd_seek.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <sstream>

namespace cli {
namespace {
using Index = ooa::DtsUhdSeekIndex;

uint64_t number(std::string_view text) {
    uint64_t n{};
    const auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, n);
    if (result.ec != std::errc{} || result.ptr != end)
        throw std::invalid_argument("expected a nonnegative integer in --ranges");
    return n;
}

Index build(std::ifstream &file, const DtsTrack *track, const DtsRanges &ranges,
            const std::string &target, const std::string &filters) {
    auto config = sized<ooa_render_config>();
    config.profile = OOA_SCENE_PROFILE;
    config.layout = targets.at(target).first;
    if (config.layout == OOA_BINAURAL) config.binaural_filters = filters.c_str();
    std::optional<Index> index;
    const auto create = [&](uint32_t rate) {
        config.sample_rate = rate;
        index.emplace(config, ranges.interval, ranges.max_checkpoints);
    };
    if (track) {
        const auto &entry = track->entries.front();
        create(entry.sample_rate);
        std::vector<uint8_t> buffer(entry.max_payload);
        for (size_t i = 0; i < track->samples.size(); ++i) {
            const auto packet = read_dts_sample(file, *track, i, buffer);
            const auto info = index->append(track->samples[i].offset, packet);
            check_dts_sample(*track, i, index->sample_rate(), info.sample_count, info.signal_count);
        }
    } else {
        ooa::dts::Framer framer;
        ooa::DtsUhdDirectoryProbe probe;
        std::array<uint8_t, 32768> buffer;
        std::span<const uint8_t> bytes;
        for (;;) {
            if (bytes.empty() && !file.eof()) {
                file.read(reinterpret_cast<char *>(buffer.data()), buffer.size());
                if (file.bad() || (file.fail() && !file.eof())) throw std::runtime_error("DTS-UHD input read failed");
                bytes = std::span(buffer).first(static_cast<size_t>(file.gcount()));
            }
            ooa::DtsUhdDirectory directory;
            const auto packet = framer.read_uhd(bytes, probe, directory);
            if (packet.status == ooa::DtsProbeStatus::end) break;
            if (packet.status == ooa::DtsProbeStatus::error)
                throw std::runtime_error(std::string(packet.error) + " at byte " + std::to_string(packet.byte_offset));
            bytes = bytes.subspan(packet.consumed_bytes);
            if (packet.status == ooa::DtsProbeStatus::need_more) continue;
            if (!index) create(directory.sample_rate);
            index->append(packet.byte_offset, packet.unit);
        }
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
} // namespace

void render_dts_ranges(const std::filesystem::path &input, const DtsTrack *track, uint32_t movie_clock,
                       const DtsRanges &ranges, const std::string &target, const std::string &filters,
                       const std::filesystem::path &wave, std::ostream &report) {
    std::ifstream schedule(ranges.file);
    std::ifstream source(input, std::ios::binary);
    if (!source || !schedule) throw std::runtime_error("cannot open DTS-UHD input or range file");
    std::vector<Window> windows;
    if (track) windows = dts_windows(*track, movie_clock);
    const auto index = build(source, track, ranges, target, filters);
    source.clear();
    if (!track) windows.push_back({0, static_cast<int64_t>(index.frames())});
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
    emit(report, {{"type", "input"}, {"codec", "dts_uhd"}, {"stream", track ? track->index : 0},
                  {"export_extent", "ranges"}, {"decoded_samples", index.decoded_frames()},
                  {"edited_samples", length}, {"sample_rate", index.sample_rate()}});
    json::object segment{{"type", "segment"}, {"rate", index.sample_rate()}, {"channels", index.channels()},
                         {"wave_mask", index.channels() > 2 || index.sample_rate() > 48000 ? mask : 0},
                         {"target", target}, {"render_profile", "scene"}, {"speakers", std::move(speakers)},
                         {"delay_samples", index.delay_samples()}, {"delay_compensated", true}};
    if (target == "binaural") segment["binaural_filters"] = filters;
    emit(report, std::move(segment));
    std::vector<Plane> planes(index.channels());
    const auto write = [&](const ooa_render_result &, std::span<const float> pcm, uint32_t first, uint32_t count) {
        for (uint32_t c = 0; c < planes.size(); ++c) planes[c] = {pcm.data() + c, index.channels()};
        output.append(planes, first, count);
    };
    const auto read = [&](uint64_t offset, std::span<uint8_t> bytes) {
        source.seekg(static_cast<std::streamoff>(offset));
        if (!source.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            throw std::runtime_error("short DTS-UHD seek read at byte " + std::to_string(offset));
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
        Index::Cost total{};
        for (auto pos = begin; pos < begin + frames; ++edit) {
            const auto offset = pos - edit->output;
            const auto n = std::min(edit->length - offset, begin + frames - pos);
            const auto cost = index.read(edit->source + offset, n, requests, read, write);
            total.preroll_frames += cost.preroll_frames;
            total.bytes_read += cost.bytes_read;
            pos += n;
        }
        emit(report, {{"type", "range"}, {"start", begin}, {"count", frames}, {"output_sample", destination},
                      {"checkpoint_frame", index.checkpoint_frame(first)}, {"preroll_frames", total.preroll_frames},
                      {"bytes_read", total.bytes_read}});
    }
    if (schedule.bad() || !requests) throw std::invalid_argument("empty or unreadable range file");
    output.close();
    emit(report, {{"type", "end"}, {"ranges", requests}, {"checkpoints", index.checkpoints()},
                  {"exported_samples", output.samples()}});
}
} // namespace cli

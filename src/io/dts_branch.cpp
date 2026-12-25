// SPDX-License-Identifier: Apache-2.0
#include "io_render.hpp"
#include "dts_error.hpp"
#include "file_identity.hpp"
#include "../cli/dts_hd_input.hpp"
#include "../cli/dts_raw.hpp"

#include <ooa/dts_seek.hpp>

namespace ooa::io {
namespace {

struct Interval {
    uint64_t first, count;
};

// Validate every interval before the first callback. The same source
// range can occur more than once, in any order, on the output clock.
std::vector<Interval> resolve(const cli::DtsBranchTimeline& timeline, std::span<const ooa_io_branch> branches) {
    const auto locate = [&](uint32_t entry) -> uint64_t {
        if (entry == OOA_IO_BRANCH_START) return 0;
        if (entry == OOA_IO_BRANCH_END) return timeline.length();
        return timeline.locate(entry);
    };
    const uint64_t origin = timeline.indexed_window().begin;
    std::vector<Interval> intervals;
    uint64_t length = 0;
    for (const auto& branch : branches) {
        const auto first = locate(branch.from_entry);
        const auto end = locate(branch.to_entry);
        if (end <= first) fail(OOA_INVALID_ARGUMENT, "dts_branch", "branch segment is empty or reversed");
        const auto count = end - first;
        if (count > UINT64_MAX - length) fail(OOA_LIMIT_EXCEEDED, "dts_branch", "branch path duration overflow");
        length += count;
        intervals.push_back({origin + first, count});
    }
    return intervals;
}

} // namespace

void dts_branch(const ooa_api_v1& api, const std::filesystem::path& path,
                const ooa_io_dts_branch_config& options, const PcmSink& sink) try {
    if (!options.branches || !options.branch_count || !options.layout || options.adapt_bed > 1 ||
        options.start_at_xll > 1 || (options.adapt_bed && options.layout == OOA_BINAURAL))
        fail(OOA_INVALID_ARGUMENT, "dts_branch", "invalid branch path or render options");
    const uint32_t profile = options.profile ? options.profile : uint32_t{OOA_DTS_NATIVE_AUTO_V1};
    if (profile < OOA_DTS_NATIVE_CORE_V1 || profile == OOA_DTS_NATIVE_ACE_V1 || profile > OOA_DTS_NATIVE_AUTO_V1)
        fail(OOA_INVALID_ARGUMENT, "dts_branch", "expected a native DTS-HD profile");
    const auto kind = cli::dts_hd_kind(profile);
    if (options.start_at_xll && !cli::supports_xll_start(kind))
        fail(OOA_INVALID_ARGUMENT, "dts_branch", "XLL start requires a Core-backed XLL or mix reader");

    const auto identity = FileIdentity::read(path);
    std::ifstream source(path, std::ios::binary);
    if (!source) fail(OOA_IO_ERROR, "dts_branch", "cannot open DTS-HD file");
    cli::DtsHdPlayback playback;
    playback.hd_file = dts::read_hd_file(source, &playback.branch_points);
    if (!playback.hd_file) fail(OOA_UNSUPPORTED, "dts_branch", "expected a .dtshd file");
    if (options.presentation >= playback.hd_file->count)
        fail(OOA_INVALID_ARGUMENT, "dts_branch", "presentation outside the DTS-HD directory");
    if (playback.hd_file->count > 1) playback.exss_presentation = options.presentation;
    playback.start_at_xll = options.start_at_xll;
    auto unit = playback.select_hd_file(cli::DtsRawInput(source, playback.hd_file).next().unit);
    playback.prepare_hd_file(path, unit, kind);
    const auto path_segments = resolve(playback.timeline(), {options.branches, options.branch_count});
    const auto reader = playback.hd_reader(profile, api.abi_minor >= 49);
    ooa_render_config config{};
    config.struct_size = sizeof(config);
    config.profile = OOA_SCENE_PROFILE;
    config.layout = options.layout;
    if (options.adapt_bed) config.required_flags = OOA_SCENE_ADAPT_BED;
    const auto index = playback.index_raw_hd(api, source, path, reader, config);
    identity.verify(path);

    std::vector<uint32_t> roles;
    if (config.layout == OOA_BINAURAL) roles = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT};
    else for (const auto& speaker : index.speakers()) roles.push_back(speaker.role);
    const auto read = [&](uint64_t offset, std::span<uint8_t> bytes) {
        cli::read_dts_at(source, offset, bytes);
    };
    const auto write = [&](const ooa_render_result&, std::span<const float> pcm, uint32_t first, uint32_t count) {
        sink(index.sample_rate(), roles, pcm.subspan(first * roles.size(), count * roles.size()));
    };
    uint64_t epoch = 0;
    for (const auto& segment : path_segments)
        index.read(segment.first, segment.count, ++epoch, read, write);
} catch (const dts::FileError& error) {
    dts_failure(error, "dts_branch");
} catch (const DtsHdSeekIndex::Error& error) {
    Failure failure{error.status, "dts_branch", error.what(), error.packet_offset};
    const auto& diagnostic = error.diagnostic;
    if (diagnostic.status == error.status) {
        failure.stage = diagnostic.stage;
        failure.detail = diagnostic.detail;
        if (diagnostic.byte_known) failure.offset = diagnostic.source_byte_offset;
        if (diagnostic.bit_known) failure.bit = diagnostic.source_bit_offset;
    }
    throw failure;
} catch (const std::out_of_range& error) {
    fail(OOA_INVALID_ARGUMENT, "dts_branch", error.what());
} catch (const std::invalid_argument& error) {
    fail(OOA_UNSUPPORTED, "dts_branch", error.what());
} catch (const std::runtime_error& error) {
    fail(OOA_CORRUPT, "dts_branch", error.what());
}

} // namespace ooa::io

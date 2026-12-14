// SPDX-License-Identifier: Apache-2.0
// IAMF in ISO base media files (IAMF v2.0.0 section 6) as read_iamf_mp4()
// reads them: box structure, sample tables, movie fragments, edit lists and
// the 'roll' sample group. The first input byte, when not zero, makes that
// read call fail; the rest is the file.
#include <ooa/iamf_mp4.hpp>
#include <ooa/iamf_reader.hpp>

#include "fuzz_support.hpp"

#include <algorithm>
#include <cstring>

namespace {
using namespace ooa;

void check_track(const IamfMp4Track& track, std::span<const std::uint8_t> file, const IamfMp4Limits& limits) {
    OOA_FUZZ_CHECK(!track.entries.empty());
    OOA_FUZZ_CHECK(track.descriptors == track.entries.front().descriptors);
    OOA_FUZZ_CHECK(track.descriptors_offset == track.entries.front().descriptors_offset);
    OOA_FUZZ_CHECK(track.samples.size() <= limits.max_samples);
    for (const auto& entry : track.entries) {
        OOA_FUZZ_CHECK(entry.descriptors_offset <= file.size());
        OOA_FUZZ_CHECK(entry.descriptors.size() <= file.size() - entry.descriptors_offset);
        // The configOBUs are the file's bytes at their offset.
        OOA_FUZZ_CHECK(entry.descriptors.empty() ||
                       std::memcmp(entry.descriptors.data(), file.data() + entry.descriptors_offset,
                                   entry.descriptors.size()) == 0);
        IamfDescriptors descriptors;
        IamfDiagnostic diagnostic;
        if (describe_iamf(entry.descriptors, true, descriptors, diagnostic) == IamfStatus::ok)
            OOA_FUZZ_CHECK(descriptors.descriptor_bytes <= entry.descriptors.size());
        else
            OOA_FUZZ_CHECK(diagnostic.byte_offset <= entry.descriptors.size());
    }
    for (const auto& sample : track.samples) {
        OOA_FUZZ_CHECK(sample.entry < track.entries.size());
        OOA_FUZZ_CHECK(sample.offset <= file.size() && sample.size <= file.size() - sample.offset);
    }
    for (const auto& edit : track.edits)
        OOA_FUZZ_CHECK(edit.media_time >= -1);
    OOA_FUZZ_CHECK(track.roll_samples <= track.samples.size());
    if (track.roll_samples)
        OOA_FUZZ_CHECK(track.roll_distance.has_value());

    // Seeking: a run never crosses a sample entry, pre-roll stays in its run.
    const std::size_t count = track.samples.size();
    const std::size_t step = std::max<std::size_t>(1, count / 64);
    for (std::size_t s = 0; s < count; s += step) {
        const auto run = iamf_mp4_run_start(track, s);
        OOA_FUZZ_CHECK(run <= s);
        for (std::size_t i = run; i < s; ++i)
            OOA_FUZZ_CHECK(track.samples[i].entry == track.samples[s].entry);
        OOA_FUZZ_CHECK(run == 0 || track.samples[run - 1].entry != track.samples[s].entry);
        const auto preroll = iamf_mp4_preroll_start(track, s);
        OOA_FUZZ_CHECK(preroll >= run && preroll <= s);
    }
    OOA_FUZZ_CHECK(iamf_mp4_run_start(track, count) == count);
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0)
        return 0;
    const unsigned fail_call = data[0];
    const std::span<const std::uint8_t> file(data + 1, size - 1);

    // Small limits keep each input fast; the code paths are the same.
    IamfMp4Limits limits;
    limits.max_box_bytes = 1u << 20;
    limits.max_samples = 1u << 12;
    limits.max_depth = 12;

    unsigned calls = 0;
    bool failed = false;
    const IamfMp4ReadAt read = [&](std::uint64_t offset, std::span<std::uint8_t> out) {
        // The reader asks only for bytes inside the file it was told about.
        OOA_FUZZ_CHECK(offset <= file.size() && out.size() <= file.size() - offset);
        if (++calls == fail_call) {
            failed = true;
            return false;
        }
        if (!out.empty())
            std::memcpy(out.data(), file.data() + offset, out.size());
        return true;
    };
    const auto result = read_iamf_mp4(file.size(), read, limits);

    if (result.status == IamfMp4Status::read_error)
        OOA_FUZZ_CHECK(failed);
    if (result.status != IamfMp4Status::ok) {
        OOA_FUZZ_CHECK(result.tracks.empty());
        OOA_FUZZ_CHECK(result.error_offset <= file.size());
        OOA_FUZZ_CHECK(!result.message.empty());
        return 0;
    }
    OOA_FUZZ_CHECK(!failed);
    OOA_FUZZ_CHECK(!result.tracks.empty() && result.iamf_entry_seen);
    OOA_FUZZ_CHECK(result.all_tracks.size() >= result.tracks.size());
    for (const auto& summary : result.all_tracks) {
        if (summary.status != IamfMp4Status::ok)
            OOA_FUZZ_CHECK(summary.iamf && summary.error_offset <= file.size());
    }
    for (const auto& track : result.tracks) {
        const auto summary = std::ranges::find_if(
            result.all_tracks, [&](const IamfMp4TrackSummary& s) { return s.index == track.index; });
        OOA_FUZZ_CHECK(summary != result.all_tracks.end());
        OOA_FUZZ_CHECK(summary->iamf && summary->status == IamfMp4Status::ok);
        check_track(track, file, limits);
    }
    return 0;
}

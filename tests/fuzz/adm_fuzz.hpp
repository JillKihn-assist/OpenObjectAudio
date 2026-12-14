// SPDX-License-Identifier: Apache-2.0
// What both ADM targets do with an opened file: AdmReader::open() with small
// limits, then the metadata, bounded reads, a rewind and a seek past the end.
// Only AdmReaderError is an accepted refusal; any other exception, a crash or
// a broken contract is a finding.
#pragma once

#include <ooa/adm_reader.hpp>

#include "fuzz_support.hpp"

#include <memory>
#include <sstream>
#include <string>

namespace ooa::fuzz {

inline AdmReaderLimits small_adm_limits() {
    AdmReaderLimits limits;
    limits.max_axml_bytes = 256 * 1024;
    limits.max_xml_expanded_name_bytes = 512 * 1024;
    limits.max_xml_nodes = 8'192;
    limits.max_xml_depth = 64;
    limits.max_graph_depth = 32;
    limits.max_expanded_paths = 4'096;
    limits.max_time_digits = 64;
    limits.max_binding_work = 200'000;
    limits.max_compiled_blocks = 4'096;
    limits.max_compiled_items = 1'024;
    limits.max_endpoint_checks = 200'000;
    limits.max_frame_metadata_bytes = 256 * 1024;
    limits.max_container_chunks = 1'024;
    limits.max_chna_slots = 1'024;
    limits.max_ds64_entries = 64;
    limits.max_pcm_bytes_per_read = 64 * 1024;
    return limits;
}

inline void check_refusal(const AdmReaderError& error) {
    OOA_FUZZ_CHECK(!error.diagnostic().message.empty());
}

// Reads a little of the file: `request` frames at a time, at most 16 times.
inline void exercise_adm(std::string file, std::uint32_t request) {
    AdmReaderOptions options;
    options.limits = small_adm_limits();
    options.epoch = 3;
    std::unique_ptr<AdmReader> reader;
    try {
        reader = AdmReader::open(std::make_unique<std::istringstream>(std::move(file)), options);
    } catch (const AdmReaderError& error) {
        check_refusal(error);
        return;
    }
    OOA_FUZZ_CHECK(reader != nullptr);
    const auto metadata = reader->metadata();
    OOA_FUZZ_CHECK(metadata != nullptr);
    OOA_FUZZ_CHECK(metadata->channels != 0 && metadata->sample_rate != 0);
    OOA_FUZZ_CHECK(reader->position() == 0);
    for (const auto& element : metadata->elements)
        OOA_FUZZ_CHECK(!element.physical_track || (*element.physical_track >= 1 &&
                                                   *element.physical_track <= metadata->channels));
    for (const auto& group : metadata->complementary_groups)
        OOA_FUZZ_CHECK(!group.members.empty());

    request = 1 + request % 4096;
    std::uint32_t first = 0;
    try {
        for (int i = 0; i < 16; ++i) {
            const auto before = reader->position();
            const auto frame = reader->read(request);
            if (!frame) {
                OOA_FUZZ_CHECK(before == metadata->readable_frames && reader->position() == before);
                break;
            }
            const auto& info = frame->data().info;
            OOA_FUZZ_CHECK(info.epoch == 3 && info.sample_rate == metadata->sample_rate);
            OOA_FUZZ_CHECK(info.sample_count >= 1 && info.sample_count <= request);
            OOA_FUZZ_CHECK(info.start_sample >= 0 && std::uint64_t(info.start_sample) == before);
            OOA_FUZZ_CHECK(reader->position() == before + info.sample_count);
            OOA_FUZZ_CHECK(reader->position() <= metadata->readable_frames);
            for (const auto& plane : frame->data().planes)
                OOA_FUZZ_CHECK(plane.samples.size() == info.sample_count);
            if (i == 0)
                first = info.sample_count;
        }
        // Rewind: the first read repeats, in the new epoch.
        reader->seek(0, 4);
        if (const auto frame = reader->read(request)) {
            OOA_FUZZ_CHECK(frame->data().info.epoch == 4 && frame->data().info.start_sample == 0);
            OOA_FUZZ_CHECK(first == 0 || frame->data().info.sample_count == first);
        }
    } catch (const AdmReaderError& error) {
        // PCM past the container's end is refused while reading.
        check_refusal(error);
    }
    const auto at = reader->position();
    try {
        reader->seek(metadata->readable_frames + 1, 5);
        OOA_FUZZ_CHECK(false && "seek past readable EOF succeeded");
    } catch (const AdmReaderError& error) {
        OOA_FUZZ_CHECK(error.diagnostic().kind == AdmErrorKind::invalid_argument);
        OOA_FUZZ_CHECK(reader->position() == at);
    }
}

} // namespace ooa::fuzz

// SPDX-License-Identifier: Apache-2.0
#include "joc_payload_selection.hpp"

#include <ooa/joc_signal_decoder.hpp>

#include <utility>

namespace ooa {
namespace {

bool table56_config(const EmdfPayloadConfig& config) noexcept {
    // Annex H.2.1.3 conditionally carries the duplication, priority and processing fields.
    return !config.duration && config.codec_data && !config.discard_unknown &&
           !config.create_duplicate && !config.remove_duplicate &&
           config.priority.value_or(0) == 0 && config.proc_allowed.value_or(0) == 0;
}

} // namespace

bool JocPayloadPair::strict_wrapper() const noexcept {
    // Association already established the mandatory equal group IDs.
    return table56_config(oamd().config) && table56_config(joc().config);
}

JocCarrierTiming JocPayloadPair::signal_timing() const noexcept {
    const auto samples = scene->data().info.sample_count;
    if (samples != JocSignalDecoder::frame_samples) return JocCarrierTiming::short_frame;
    const auto& config = joc().config;
    // Without an explicit shift the decoder schedules the parameters at their owner's start.
    if (config.sample_offset.value_or(0) != 0) return JocCarrierTiming::shifted_joc;
    if (config.duration && *config.duration != samples) return JocCarrierTiming::partial_joc;
    return JocCarrierTiming::frame;
}

JocPayloadSelection select_joc_payloads(const DecodedBaseFrame& frame) {
    std::size_t oamd_count = 0, joc_count = 0;
    bool earlier_oamd = false, earlier_joc = false;
    JocPayloadSelection selected{};
    auto record = [&](std::optional<JocCarrierPayload>& single, std::size_t& count,
                      const EmdfPayload& p, std::size_t region) {
        if (++count == 1) single = JocCarrierPayload{frame.scene, region, p};
        else single.reset();
    };
    for (std::size_t r = 0; r < frame.regions.size(); ++r) {
        const auto& region = frame.regions[r];
        const auto& blob = frame.scene->data().blobs[r];
        const bool owner = blob.source_byte_offset == frame.metadata_owner_byte_offset;
        for (std::size_t c = 0; c < region.container_starts.size(); ++c) {
            auto container = frame.container(r, c);
            std::optional<std::size_t> oamd, joc;
            for (std::size_t p = 0; p < container.payloads.size(); ++p) {
                const auto id = container.payloads[p].id;
                if (id == 11) {
                    if (owner) {
                        record(selected.oamd, oamd_count, container.payloads[p], r);
                        oamd = p;
                    } else {
                        earlier_oamd = true;
                    }
                } else if (id == 14) {
                    if (owner) {
                        record(selected.joc, joc_count, container.payloads[p], r);
                        joc = p;
                    } else {
                        earlier_joc = true;
                    }
                }
            }
            if (oamd && joc && oamd_count == 1 && joc_count == 1) {
                selected.pair = JocPayloadPair{frame.scene, r, region.kind, region.stream_type,
                                               region.substream_id, region.block_index, region.container_starts[c],
                                               std::move(container), *oamd, *joc};
            }
        }
    }

    using Status = JocCarrierStatus;
    const auto association = [&] {
        if (oamd_count > 1 && joc_count > 1) return Status::ambiguous_payloads;
        if (oamd_count > 1) return Status::duplicate_oamd;
        if (joc_count > 1) return Status::duplicate_joc;
        if (!oamd_count && !joc_count)
            return earlier_oamd || earlier_joc ? Status::wrong_owner : Status::missing_both;
        if (!oamd_count) return earlier_oamd ? Status::split_owners : Status::missing_oamd;
        if (!joc_count) return earlier_joc ? Status::split_owners : Status::missing_joc;
        if (!selected.pair) return Status::split_containers;
        const auto& oamd_group = selected.oamd->payload.config.group_id;
        const auto& joc_group = selected.joc->payload.config.group_id;
        if (!oamd_group || !joc_group) return Status::missing_group;
        if (oamd_group != joc_group) return Status::different_groups;
        return Status::ok;
    };
    selected.status = association();
    if (selected.status != Status::ok) selected.pair.reset();
    return selected;
}

} // namespace ooa

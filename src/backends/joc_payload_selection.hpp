// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ffmpeg_eac3_decoder.hpp"

namespace ooa {

enum class JocCarrierStatus {
    ok, missing_both, missing_oamd, missing_joc, wrong_owner, split_owners,
    split_containers, missing_group, different_groups, duplicate_oamd, duplicate_joc,
    ambiguous_payloads
};

// The signal worker accepts one whole 1536-sample interval per parameter set.
// partial_joc denotes an explicit duration differing from that interval; the
// exact value, including durations extending into the next frame, is in joc().
// OAMD has its own event clock and its own configuration in oamd().config.
enum class JocCarrierTiming { frame, short_frame, shifted_joc, partial_joc };

struct JocPayloadPair {
    // Owns the packed region bytes backing the container's payload and protection views.
    std::shared_ptr<const SceneFrame> scene;
    std::size_t region_index{};
    Eac3RegionKind region_kind{};
    Eac3StreamType stream_type{};
    unsigned substream_id{};
    int block_index{};
    std::size_t container_start_bit{}; // Within scene->data().blobs[region_index].
    EmdfContainer container;
    std::size_t oamd_index{}, joc_index{};

    [[nodiscard]] const EmdfPayload& oamd() const noexcept { return container.payloads[oamd_index]; }
    [[nodiscard]] const EmdfPayload& joc() const noexcept { return container.payloads[joc_index]; }
    [[nodiscard]] bool strict_wrapper() const noexcept; // TS 103 420 §8.2 Table 56.
    [[nodiscard]] JocCarrierTiming signal_timing() const noexcept;
};

// One unique payload in the selected programme's metadata-owner syncframe.
struct JocCarrierPayload {
    std::shared_ptr<const SceneFrame> scene;
    std::size_t region_index{};
    EmdfPayload payload;
    [[nodiscard]] const NativeBlob& blob() const noexcept { return scene->data().blobs[region_index]; }
};

struct JocPayloadSelection {
    JocCarrierStatus status;
    std::optional<JocPayloadPair> pair;
    // Individually unique in the owner; usable for inspection even when association fails.
    std::optional<JocCarrierPayload> oamd, joc;
};

// Worker operation on one successfully decoded time group.
[[nodiscard]] JocPayloadSelection select_joc_payloads(const DecodedBaseFrame& frame);

} // namespace ooa

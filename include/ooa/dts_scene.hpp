// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_decoder.hpp>
#include <ooa/scene_frame.hpp>

namespace ooa {

// Worker operation. The frame owns one DirectSpeakers bed (element 1) in
// decoded speaker order. Signal IDs are the SpeakerRole value plus one,
// independent of the interleaved channel index. HD Mode 1 objects use
// element and signal 256 + index. start_sample is in decoded
// samples within epoch. The caller retains profile and fallback reporting.
[[nodiscard]] SceneFrameResult bind_dts_scene(const DtsPcmResult& pcm, std::uint64_t epoch,
                                              std::int64_t start_sample);

} // namespace ooa

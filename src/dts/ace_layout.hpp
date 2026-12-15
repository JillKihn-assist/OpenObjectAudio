// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/speaker_layout.hpp>

namespace ooa::dts::ace {

// The declared presentation in activity-mask order, with each left channel
// preceding its right partner. ACE payloads are grouped by stream type.
[[nodiscard]] SpeakerLayout read_layout(std::span<const std::uint8_t> metadata,
                                        unsigned mono_count, unsigned stereo_count, unsigned lfe_count);

} // namespace ooa::dts::ace

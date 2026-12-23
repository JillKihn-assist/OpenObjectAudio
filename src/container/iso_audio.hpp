// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "audio_file.hpp"

namespace ooa::container {

// QuickTime can precede the movie with a media or padding atom and omit ftyp.
[[nodiscard]] bool recognizes_iso_audio(std::span<const std::uint8_t> prefix) noexcept;
[[nodiscard]] bool recognizes_iso_audio(std::uint64_t size, const ReadAt& read);

} // namespace ooa::container

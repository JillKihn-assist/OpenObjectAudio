// SPDX-License-Identifier: Apache-2.0
#include "ooa/eac3_stream_framer.hpp"

#include <algorithm>

namespace ooa {

Eac3FramingResult Eac3StreamFramer::push(std::span<const std::uint8_t> bytes) noexcept {
    if (failure_ != Eac3Error::none)
        return {Eac3FramingStatus::error, 0, frame_start_, failure_, {}};
    if (closed_)
        return {Eac3FramingStatus::invalid_state, 0, accepted_, Eac3Error::none, {}};
    if (buffered_ == 0)
        frame_start_ = accepted_;

    std::size_t consumed = 0;
    while (!bytes.empty()) {
        const auto count = std::min(bytes.size(), required_ - buffered_);
        std::copy_n(bytes.begin(), count, buffer_.begin() + buffered_);
        buffered_ += count;
        accepted_ += count;
        consumed += count;
        bytes = bytes.subspan(count);
        if (buffered_ != required_)
            break;

        if (header_.frame_bytes == 0) {
            const auto parsed = parse_eac3_syncframe_header(
                std::span<const std::uint8_t>(buffer_).first(buffered_));
            if (parsed.error == Eac3Error::truncated_header) {
                required_ = buffer_[0] == 0x77 ? 8 : 7; // AC-3 acmod and lfeon.
                continue;
            }
            if (parsed.error != Eac3Error::none) {
                failure_ = parsed.error;
                return {Eac3FramingStatus::error, consumed, frame_start_, failure_, {}};
            }
            header_ = parsed.header;
            required_ = header_.frame_bytes;
        } else {
            const Eac3SyncframeView view{
                header_, std::span<const std::uint8_t>(buffer_).first(required_)};
            header_ = {};
            buffered_ = 0;
            required_ = 6;
            return {Eac3FramingStatus::frame_ready, consumed, frame_start_, Eac3Error::none, view};
        }
    }
    return {Eac3FramingStatus::need_input, consumed, frame_start_, Eac3Error::none, {}};
}

Eac3FramingResult Eac3StreamFramer::finish() noexcept {
    closed_ = true;
    if (failure_ == Eac3Error::none && buffered_ != 0)
        failure_ = header_.frame_bytes == 0 ? Eac3Error::truncated_header : Eac3Error::truncated_frame;
    if (failure_ != Eac3Error::none)
        return {Eac3FramingStatus::error, 0, frame_start_, failure_, {}};
    return {Eac3FramingStatus::end, 0, accepted_, Eac3Error::none, {}};
}

void Eac3StreamFramer::reset() noexcept {
    buffered_ = 0;
    required_ = 6;
    accepted_ = 0;
    frame_start_ = 0;
    header_ = {};
    failure_ = Eac3Error::none;
    closed_ = false;
}

} // namespace ooa

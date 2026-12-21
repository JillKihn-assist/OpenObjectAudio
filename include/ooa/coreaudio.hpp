// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/coreaudio_ac3.hpp>

namespace ooa::hdmi {

// macOS HDMI/DisplayPort. The host owns exclusive access and negotiates
// both sides of the stream. Keep all public calls on one control thread.
class CoreAudioOutput {
public:
    using State = CoreAudioAc3::State;
    using Status = CoreAudioAc3::Status;

    // Pass the exact negotiated AudioFormatID. AC-3 (cac3) is documented.
    // E-AC-3 (cec3, cc+3, cd+3) and TrueHD MAT 1.0 (mtct, mtc+) are
    // experimental. The adapter never selects or substitutes a format ID.
    // Preload a fresh transport ABI 1.5 queue and lend it until stop().
    // Status clocks use two-word HAL frames, including for MAT (768 kHz).
    [[nodiscard]] Status start(std::uint32_t device_id, std::uint32_t stream_id,
                               ooa_transport* queue, std::uint32_t format_id) {
        return output_.start_route(device_id, stream_id, queue, format_id);
    }
    // Poll on the control thread. A running-state notification triggers a HAL query.
    [[nodiscard]] Status status() const noexcept { return output_.status(); }

    // Retain the adapter and its code and retry while cleanup_pending.
    [[nodiscard]] Status stop() noexcept { return output_.stop(); }

private:
    CoreAudioAc3 output_;
};

} // namespace ooa::hdmi

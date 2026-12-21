// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/transport.h>

#include <cstdint>
#include <memory>

namespace ooa::hdmi {

// macOS host adapter. All public calls, including destruction, belong to
// one control thread. The host negotiates the device and guarantees this
// adapter is the only writer to the stream, including within its process.
class CoreAudioAc3 {
public:
    enum class State {
        stopped, running, drained, busy, invalid_source, unavailable,
        interrupted, discontinuity, underrun
    };

    struct Status {
        State state{State::stopped};
        std::int32_t os_status{}; // First HAL error for this run or the current cleanup retry.
        std::uint32_t carrier_rate_hz{}; // Two-word frames on the HAL clock.
        std::uint64_t submitted_frames{}; // Excludes prefetch and unused HAL buffer space.
        double first_output_sample{};     // Valid when submitted_frames > 0.
        bool cleanup_pending{};           // Call stop again to finish unregistering.
    };

    CoreAudioAc3();
    ~CoreAudioAc3();
    CoreAudioAc3(const CoreAudioAc3&) = delete;
    CoreAudioAc3& operator=(const CoreAudioAc3&) = delete;

    // Explicitly start the selected exclusive HDMI/DP output. Preload a fresh
    // OOA_TRANSPORT_AC3 queue with at least one complete AC-3 period. The
    // queue is borrowed until stop. See <ooa/coreaudio.hpp> for other formats.
    [[nodiscard]] Status start(std::uint32_t device_id, std::uint32_t stream_id,
                               ooa_transport* queue);
    // Poll on the control thread. A running-state notification triggers a HAL query.
    [[nodiscard]] Status status() const noexcept;

    // Quiesce the consumer before resetting/destroying the queue. While
    // cleanup_pending is true, retain the adapter and its code and retry
    // stop. After an interruption, reselect the route and resume at an AU.
    [[nodiscard]] Status stop() noexcept;

private:
    friend class CoreAudioOutput;
    [[nodiscard]] Status start_route(std::uint32_t device_id, std::uint32_t stream_id,
                                     ooa_transport* queue, std::uint32_t format_id);
    struct Run;
    std::unique_ptr<Run> run_;
    Status last_{};
};

} // namespace ooa::hdmi

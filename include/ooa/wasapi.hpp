// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/transport.h>

#include <cstdint>
#include <memory>

namespace ooa::wasapi {

// Windows exclusive IEC 61937 output. Use one COM-initialized host worker
// for all calls including destruction. There is no internal playback thread.
class Output {
public:
    struct Settings {
        // The host identifies the decoded presentation and keeps it fixed.
        std::uint32_t content_rate_hz{}, speaker_mask{}, average_bytes_per_sec{};
        std::uint32_t requested_frames{}; // Carrier frames. Zero requests the first IEC period.
        std::uint64_t total_frames{};     // Exact carrier length if known, or zero for streaming.
    };

    enum class State {
        stopped, running, drained, busy, invalid_source, unsupported_format,
        unavailable, interrupted, timeout, underrun, discontinuity, incomplete_packet
    };

    struct Status {
        State state{State::stopped};
        std::int32_t hresult{}; // First failed system operation, including Stop.
        std::uint32_t carrier_rate_hz{}, buffer_frames{}, trailing_frames{};
        std::uint64_t submitted_frames{}; // Successful full releases, including prefill.
        std::uint64_t clock_frequency{}, clock_position{}, qpc_100ns{};
    };

    Output();
    ~Output();
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

    // Preload a fresh transport 1.5 queue with enough data for one buffer.
    // Negotiation only peeks. Prefill consumes data even if Start fails.
    // Only this adapter may read until stop or a terminal return. busy
    // leaves an active run intact.
    [[nodiscard]] Status start(const wchar_t* endpoint_id, ooa_transport* queue, Settings settings);

    // Service one event, or drain the last packet. A temporary GetBuffer
    // failure can defer submission to the next event. Supply a positive,
    // finite timeout shared by event wait and drain. Reopen from a fresh
    // AU boundary after failure.
    [[nodiscard]] Status pump(std::uint32_t timeout_ms = 2000) noexcept;
    [[nodiscard]] Status stop() noexcept;

private:
    struct Run;
    std::unique_ptr<Run> run_;
};

} // namespace ooa::wasapi

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wasapi_format.hpp"

#include <ooa/wasapi.hpp>

#include <chrono>
#include <cstring>
#include <new>

namespace ooa::wasapi {

// Pc distinguishes AC-3 from E-AC-3 on their shared transport type.
// All other stream properties come from the producer's validated AU.
inline iec::Inspection identify(const ooa_transport_period& first) {
    using enum iec::Format;
    iec::Inspection stream;
    switch (first.pc & 31) {
    case 1: stream.format = ac3; break;
    case 21: stream.format = eac3; break;
    case 11: case 12: case 13: stream.format = dts_core; break;
    case 17: stream.format = first.pc & 0x800 ? dts_uhd : dts_hd; break;
    case 22: stream.format = truehd_mat; break;
    default: return {};
    }
    stream.accept(first.carrier_rate_hz, first.carrier_channels, first.carrier_frames);
    stream.source_rate_hz = first.source_rate_hz;
    stream.source_channels = first.source_channels;
    return stream;
}

// The same negotiation and packet lifecycle runs against the Windows
// client and the in-memory endpoint used by the platform-neutral tests.
template<class Endpoint, class Clock = std::chrono::steady_clock>
class Session {
    using State = Output::State;
    using Status = Output::Status;
    Endpoint& device_;
    Status status_{};
    ooa_transport* queue_{};
    decltype(ooa_transport_api_v1::read_output) read_{};
    std::unique_ptr<std::uint8_t[]> packet_;
    std::uint32_t stride_{}, bytes_{};
    std::uint64_t total_{};
    bool retry_{};
    typename Clock::time_point last_progress_{};

    Status close(State result, std::int32_t error = 0) noexcept {
        const auto cleanup = device_.close(status_.state == State::running);
        if (cleanup && !error) {
            error = cleanup;
            if (result == State::drained || result == State::stopped) result = Endpoint::failure(error);
        }
        status_.state = result;
        status_.hresult = error;
        queue_ = nullptr;
        packet_.reset();
        return status_;
    }

    Status failed(std::int32_t hr) noexcept { return close(Endpoint::failure(hr), hr); }

    std::int64_t duration(std::uint32_t frames) const noexcept {
        const auto rate = status_.carrier_rate_hz;
        return (10000000LL * frames + rate / 2) / rate;
    }

    State prepare() noexcept {
        const auto sent = status_.submitted_frames;
        std::uint32_t filled{};
        while (filled < bytes_) {
            ooa_transport_delivery next{};
            const auto rc = read_(queue_, packet_.get() + filled, bytes_ - filled, &next);
            if (rc == OOA_TRANSPORT_END) {
                status_.trailing_frames = filled / stride_;
                if (total_ && sent + status_.trailing_frames != total_) return State::invalid_source;
                return filled ? State::incomplete_packet : State::drained;
            }
            if (rc == OOA_TRANSPORT_NEED_INPUT) return State::underrun;
            if (rc != OOA_TRANSPORT_OK) return State::invalid_source;
            if (next.first_carrier_frame != sent + filled / stride_) return State::discontinuity;
            filled += next.byte_count;
        }
        return total_ && sent >= total_ ? State::invalid_source : State::running;
    }

    std::int32_t submit() noexcept {
        std::uint8_t* buffer{};
        if (auto hr = device_.get_buffer(status_.buffer_frames, buffer)) {
            // An exclusive client can receive a notification with no
            // writable packet. Retain this packet for the next event.
            if (hr != Endpoint::buffer_error || retry_ || status_.state != State::running) return hr;
            retry_ = true;
            return 0;
        }
        retry_ = false;
        std::memcpy(buffer, packet_.get(), bytes_);
        const auto hr = device_.release_buffer(status_.buffer_frames);
        if (!hr) status_.submitted_frames += status_.buffer_frames;
        return hr;
    }

    bool sample_clock(typename Clock::time_point deadline) noexcept {
        std::uint64_t position{}, qpc{};
        auto hr = device_.position(position, qpc);
        // S_FALSE indicates an imprecise reading. Bound the retry.
        if (hr == 1) hr = device_.position(position, qpc);
        if (hr) {
            failed(hr);
            return false;
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            close(State::timeout);
            return false;
        }
        if (position < status_.clock_position || qpc < status_.qpc_100ns) {
            close(State::discontinuity);
            return false;
        }
        if (position > status_.clock_position) last_progress_ = now;
        status_.clock_position = position;
        status_.qpc_100ns = qpc;
        return true;
    }

    double played_seconds() const noexcept {
        return static_cast<double>(status_.clock_position) / static_cast<double>(status_.clock_frequency);
    }

public:
    explicit Session(Endpoint& device) : device_(device) {}
    ~Session() { stop(); }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    Status start(const wchar_t* id, ooa_transport* queue, Output::Settings settings) {
        if (status_.state == State::running) return {State::busy};
        status_ = {};
        retry_ = false;
        if (!id || !*id) return close(State::unavailable);
        ooa_transport_api_v1 api{};
        ooa_transport_period first{};
        if (ooa_transport_get_api(1, 5, sizeof(api), &api) != OOA_TRANSPORT_OK ||
            api.peek_output(queue, &first) != OOA_TRANSPORT_OK ||
            first.first_carrier_frame != 0) return close(State::invalid_source);
        const auto stream = identify(first);
        if (!stream.periods) return close(State::unsupported_format);
        std::array<std::uint8_t, 52> descriptor{};
        try {
            descriptor = describe(stream, {settings.content_rate_hz, settings.speaker_mask,
                                           settings.average_bytes_per_sec});
        } catch (const std::invalid_argument&) {
            return close(State::unsupported_format);
        }
        status_.carrier_rate_hz = stream.rate_hz;
        if (auto hr = device_.open(id, descriptor)) return failed(hr);
        std::int64_t minimum{};
        if (auto hr = device_.minimum_period(minimum)) return failed(hr);
        const auto frames = settings.requested_frames ? settings.requested_frames : stream.min_frames;
        auto hr = device_.initialize(std::max(minimum, duration(frames)));
        if (hr == Endpoint::not_aligned) {
            std::uint32_t aligned{};
            if (auto error = device_.size(aligned)) return failed(error);
            if (!aligned) return close(State::unavailable);
            if (auto error = device_.reactivate()) return failed(error);
            hr = device_.initialize(duration(aligned));
        }
        if (hr) return failed(hr);
        if (auto error = device_.size(status_.buffer_frames)) return failed(error);
        // WASAPI limits exclusive pull-mode buffers to five seconds.
        if (!status_.buffer_frames || status_.buffer_frames > 5 * stream.rate_hz)
            return close(State::unavailable);
        total_ = settings.total_frames;
        status_.trailing_frames = static_cast<std::uint32_t>(total_ % status_.buffer_frames);
        if (status_.trailing_frames) return close(State::incomplete_packet);

        stride_ = 2u * stream.channels;
        bytes_ = stride_ * status_.buffer_frames;
        packet_.reset(new (std::nothrow) std::uint8_t[bytes_]);
        if (!packet_) return close(State::unavailable);
        queue_ = queue;
        read_ = api.read_output;
        if (auto error = device_.connect(status_.clock_frequency)) return failed(error);
        if (!status_.clock_frequency) return close(State::unavailable);
        if (auto state = prepare(); state != State::running) return close(state);
        if (auto error = submit()) return failed(error);
        if (auto error = device_.start()) return failed(error);
        status_.state = State::running;
        last_progress_ = Clock::now();
        return status_;
    }

    Status pump(std::uint32_t timeout_ms) noexcept {
        if (status_.state != State::running) return status_;
        if (!timeout_ms || timeout_ms == UINT32_MAX) return close(State::timeout);
        const auto timeout = std::chrono::milliseconds(timeout_ms);
        const auto deadline = Clock::now() + timeout;
        if (auto hr = device_.wait(timeout_ms)) return failed(hr);
        if (!sample_clock(deadline)) return status_;
        if (Clock::now() - last_progress_ >= timeout) return close(State::timeout);
        const auto end = static_cast<double>(status_.submitted_frames) / status_.carrier_rate_hz;
        const auto state = retry_ ? State::running : prepare();
        if (state == State::drained || state == State::incomplete_packet) {
            // The wakeup means a packet is writable, not that the previous
            // one has played. Stop only once the device clock catches up.
            while (played_seconds() < end) {
                device_.wait_for_clock();
                if (!sample_clock(deadline)) return status_;
            }
            return close(state);
        }
        if (state != State::running) return close(state);
        if (played_seconds() > end) return close(State::discontinuity);
        if (auto hr = submit()) return failed(hr);
        return status_;
    }

    Status stop() noexcept {
        return status_.state == State::running ? close(State::stopped) : status_;
    }
};

} // namespace ooa::wasapi

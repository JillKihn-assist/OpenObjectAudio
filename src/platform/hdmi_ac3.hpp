// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hdmi_formats.hpp"

#include <ooa/coreaudio_ac3.hpp>

#include <array>
#include <atomic>
#include <cstring>
#include <thread>

namespace ooa::hdmi {

// One run, one consumer. Keeping an entire period lets a variable-size
// callback cross an AU boundary without ever publishing a partial AU from
// the producer. The host may poll the submitted clock on its control thread.
class Ac3Delivery {
    using State = CoreAudioAc3::State;
    static constexpr unsigned frames = 1536, stride = 4;
    std::array<std::uint8_t, frames * stride> period_{};
    ooa_transport* queue_{};
    // read_output has a nonblocking contract in the C ABI. Preserve that
    // contract across the indirect call for Clang's callback analysis.
#if __has_cpp_attribute(clang::nonblocking)
    using Read = decltype(ooa_transport_api_v1::read_output) [[clang::nonblocking]];
#else
    using Read = decltype(ooa_transport_api_v1::read_output);
#endif
    Read read_{};
    std::uint32_t rate_{}, cursor_{};
    bool at_end_{};
    double first_sample_{}, next_sample_{}, previous_wakeup_{};
    std::atomic<std::uint64_t> submitted_{};
    std::atomic<State> state_{State::running};
    std::atomic_flag active_{};

    void transfer(std::uint8_t* dst, unsigned bytes, double now, double output) noexcept {
        if (!dst || !bytes || bytes % stride) return interrupt();
        const auto start = submitted_.load();
        // inNow includes wakeup jitter. Require forward progress even during
        // drain, but apply the frame cadence only to inOutputTime.
        if (!std::isfinite(now) || !std::isfinite(output) || now > output ||
            (start && (now <= previous_wakeup_ || std::abs(output - next_sample_) >= 0.5)))
            return interrupt(State::discontinuity);
        previous_wakeup_ = now;
        if (!start) first_sample_ = next_sample_ = output;
        next_sample_ += bytes / stride;

        unsigned copied = 0;
        State result = State::running;
        while (!at_end_ && copied < bytes) {
            if (cursor_ == frames) {
                ooa_transport_delivery block{};
                const auto status = read_(queue_, period_.data(), period_.size(), &block);
                if (status == OOA_TRANSPORT_END) {
                    at_end_ = true;
                    break;
                }
                if (status != OOA_TRANSPORT_OK) {
                    result = status == OOA_TRANSPORT_NEED_INPUT ? State::underrun : State::invalid_source;
                    break;
                }
                // The AC-3 producer fixes the format until reset and publishes
                // whole periods. A changed clock means this consumer lost data.
                if (block.first_carrier_frame != start + copied / stride) {
                    result = State::discontinuity;
                    break;
                }
                cursor_ = 0;
            }
            if (state_.load() != State::running) break;
            const auto take = std::min(bytes - copied, (frames - cursor_) * stride);
            std::memcpy(dst + copied, period_.data() + cursor_ * stride, take);
            copied += take;
            cursor_ += take / stride;
        }

        // HAL supplies a zeroed fixed-packet buffer. Leave its unused suffix
        // untouched. The last scheduled frames can still be in flight at EOF.
        const auto count = start + copied / stride;
        submitted_.store(count);
        if (at_end_ && now >= first_sample_ + static_cast<double>(count)) result = State::drained;
        if (result != State::running) interrupt(result);
    }

public:
    // Consume the first period on the control thread. The shared transport
    // type also accepts E-AC-3 and the queue handle itself is opaque.
    bool prime(ooa_transport* queue) noexcept {
        ooa_transport_api_v1 api{};
        if (ooa_transport_get_api(1, 1, sizeof(api), &api) != OOA_TRANSPORT_OK) return false;
        ooa_transport_delivery first{};
        if (api.read_output(queue, period_.data(), period_.size(), &first) != OOA_TRANSPORT_OK ||
            first.first_carrier_frame != 0 || first.carrier_channels != 2 || first.carrier_frames != frames ||
            (iec::word(period_, 4) & 31) != 1) return false;
        queue_ = queue;
        read_ = static_cast<Read>(api.read_output);
        rate_ = first.carrier_rate_hz;
        return true;
    }

    bool accepts(double nominal_rate, const StreamFormat& physical, const StreamFormat& io) const {
        iec::Inspection ac3{};
        ac3.format = iec::Format::ac3;
        ac3.accept(rate_, 2, frames);
        return nominal_rate == rate_ && physical.rate == rate_ && io.rate == rate_ &&
               route(ac3, {&physical, 1}, {&io, 1}) == Evidence::documented;
    }

    CoreAudioAc3::Status status() const noexcept {
        const auto state = state_.load();
        const auto count = submitted_.load();
        return {state, 0, rate_, count, count ? first_sample_ : 0.0};
    }

    void interrupt(State reason = State::interrupted) noexcept {
        auto expected = State::running;
        state_.compare_exchange_strong(expected, reason);
    }

    void render(void* dst, unsigned bytes, double now, double output) noexcept {
        if (active_.test_and_set()) return interrupt();
        if (state_.load() == State::running) transfer(static_cast<std::uint8_t*>(dst), bytes, now, output);
        active_.clear();
    }

    void stop() noexcept {
        interrupt(State::stopped);
        // After cancellation no new callback may read the borrowed queue.
        // Wait on the control thread for a callback already inside transfer.
        while (active_.test()) std::this_thread::yield();
    }
};

} // namespace ooa::hdmi

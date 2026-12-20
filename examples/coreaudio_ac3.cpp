// SPDX-License-Identifier: Apache-2.0
// Worker-thread example. The caller selects and negotiates the exclusive
// device and stream before this call. If cleanup_pending is set, keep the
// adapter alive and retry stop() before releasing the route or unloading.
#include <ooa/coreaudio_ac3.hpp>

#include <atomic>
#include <chrono>
#include <limits>
#include <span>
#include <thread>

using ooa::hdmi::CoreAudioAc3;

CoreAudioAc3::Status send_ac3(CoreAudioAc3& output, std::uint32_t device, std::uint32_t stream,
                             std::span<const std::span<const std::uint8_t>> units,
                             const std::atomic_bool& cancel) {
    using State = CoreAudioAc3::State;
    ooa_transport_api_v1 api{};
    ooa_transport* handle{};
    if (ooa_transport_get_api(1, 1, sizeof(api), &api) != OOA_TRANSPORT_OK ||
        api.create(OOA_TRANSPORT_AC3, &handle) != OOA_TRANSPORT_OK)
        return {State::invalid_source};
    const std::unique_ptr<ooa_transport, decltype(api.destroy)> queue(handle, api.destroy);
    if (api.prepare_output(handle, 8) != OOA_TRANSPORT_OK) return {State::invalid_source};

    bool finished = false;
    const auto fill = [&] {
        ooa_transport_result result{};
        while (!units.empty()) {
            const auto au = units.front();
            if (au.size() > std::numeric_limits<std::uint32_t>::max()) return false;
            const auto status = api.push(handle, au.data(), static_cast<std::uint32_t>(au.size()), &result);
            if (status == OOA_TRANSPORT_OUTPUT_FULL) return true; // Retry this AU on the next pass.
            if (status != OOA_TRANSPORT_OK) return false;
            units = units.subspan(1);
        }
        finished = api.finish(handle, &result) == OOA_TRANSPORT_OK;
        return finished;
    };

    if (!fill()) return {State::invalid_source};
    if (cancel.load()) return {};
    auto status = output.start(device, stream, handle);
    if (status.state == State::busy || status.cleanup_pending) return status;
    while (status.state == State::running && !cancel.load()) {
        if (!finished && !fill()) {
            status = output.stop();
            status.state = State::invalid_source;
            return status;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        status = output.status();
    }
    return output.stop();
}

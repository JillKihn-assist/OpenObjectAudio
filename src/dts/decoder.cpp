// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_decoder.hpp>
#include "native_auto.hpp"

namespace ooa {

struct DtsDecoder::State {
    explicit State(DtsPresentation presentation) : decoder({}, presentation) {}
    dts::NativeAutoDecoder decoder;
    bool failed{};
};

DtsDecoder::DtsDecoder(DtsPresentation presentation) : presentation_(presentation) {}
DtsDecoder::~DtsDecoder() = default;
void DtsDecoder::reset() noexcept { state_.reset(); }

DtsPcmResult DtsDecoder::preroll(std::span<const std::uint8_t> bytes) {
    return consume(bytes, true);
}

DtsPcmResult DtsDecoder::decode(std::span<const std::uint8_t> bytes) {
    return consume(bytes, false);
}

DtsPcmResult DtsDecoder::consume(std::span<const std::uint8_t> bytes, bool preroll) {
    if (!state_) state_ = std::make_unique<State>(presentation_);
    if (state_->failed) return {.error = "DTS decoder requires reset", .failure = DtsDecodeFailure::backend};
    state_->failed = true;
    auto& decoder = state_->decoder;
    auto result = decoder.decode(bytes, preroll);
    // This interface returns a single owned frame per call. Multi-AU
    // Core windows require the streaming reader's pending-input protocol.
    if (!result && result.error.empty() && decoder.pending_core_aus())
        return {.error = "split DTS Core requires a streaming reader", .failure = DtsDecodeFailure::unsupported};
    state_->failed = !result.error.empty();
    return result;
}

} // namespace ooa

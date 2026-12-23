// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/mpegh_stream.hpp>

#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

class ObjectMetadata;
class HoaAmbience;

// PCM slots for one element. Only a CPE has a second slot.
struct FdElement {
    MpeghChannelElement::Type type;
    unsigned first, second{};
};

// One 48 kHz FD programme, sharing the FFT plans across all signals.
class FdChannels {
public:
    // trailing_fills holds the default byte length (0 if none) of each fill
    // extension element coded after the last channel element.
    explicit FdChannels(std::vector<FdElement> elements, bool element_lengths = false,
                        std::vector<unsigned> trailing_fills = {});
    ~FdChannels();
    FdChannels(FdChannels&&) noexcept;
    FdChannels& operator=(FdChannels&&) noexcept;
    void reset() noexcept;
    // From the first core element through AU alignment. Parse every
    // spectrum before committing any overlap, arithmetic state or PCM.
    [[nodiscard]] std::string_view decode(BitReader bits, std::span<float> interleaved,
                                          bool independent = true, ObjectMetadata* oam = nullptr,
                                          HoaAmbience* hoa = nullptr);
private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa::mpegh

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_bits.hpp"
#include "lbr_clock.hpp"

#include <random>
#include <vector>

namespace ooa::dts::lbr {

class Residual {
public:
    // rate is the source PCM clock. Each retained channel occupies
    // clock.coded_frames in output. channels counts all coded channels.
    // Bands contain 128 consecutive residual samples, initially zero.
    void decode(const Chunks& chunks, unsigned channels, unsigned rate, unsigned bitrate,
                std::span<float> output, LbrClock clock = {}, Mix mix = Mix::original);

private:
    struct Predictor {
        std::array<double, 8> taps{}, delay{};
    };
    struct Channel {
        std::array<Predictor, 3> lpc{};
        std::array<float, 8> balance{1, 1, 1, 1, 1, 1, 1, 1};
    };
    std::vector<Channel> history_;
    std::minstd_rand noise_;
};

} // namespace ooa::dts::lbr

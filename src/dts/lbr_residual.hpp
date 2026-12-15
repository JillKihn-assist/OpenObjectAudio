// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_bits.hpp"
#include "lbr_clock.hpp"

#include <random>
#include <vector>

namespace ooa::dts::lbr {

class Residual {
public:
    // rate is the source PCM clock. Each coded channel, including the
    // optional downmix pair, occupies clock.coded_frames in output.
    // Bands contain 128 consecutive residual samples, initially zero.
    void decode(const Chunks& chunks, unsigned channels, unsigned rate, unsigned bitrate,
                std::span<float> output, LbrClock clock = {});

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

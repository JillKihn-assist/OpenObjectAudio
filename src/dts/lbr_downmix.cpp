// SPDX-License-Identifier: Apache-2.0
#include "lbr_downmix.hpp"

namespace ooa::dts::lbr {

StereoDownmix::StereoDownmix(Bytes ecs, unsigned channels, unsigned bands) {
    if (ecs.empty()) return;

    // TS 102 114 V1.3.1 §9.4.10 gives the loop order for V1.6.1
    // Table 9-38: skip the mix pair, then visit [startSB, endSB).
    Bits bits(ecs);
    begin_ = bits.read(7);
    end_ = bits.read(7);
    if (channels <= 2 || begin_ > end_ || end_ > bands)
        throw std::string_view("invalid_dts_lbr_downmix_range");

    grid_.resize((channels - 2) * (end_ - begin_));
    for (auto& band : grid_)
        for (auto& source : band)
            if (bits.read(1)) source = 1 + bits.read(1);

    const auto padding = static_cast<unsigned>(bits.remaining());
    if (padding > 7 || bits.read(padding))
        throw std::string_view("invalid_dts_lbr_downmix_padding");
}

StereoDownmix::Sources StereoDownmix::sources(unsigned channel, unsigned band) const noexcept {
    if (channel < 2 || band < begin_ || band >= end_) return {};
    return grid_[(channel - 2) * (end_ - begin_) + band - begin_];
}

} // namespace ooa::dts::lbr

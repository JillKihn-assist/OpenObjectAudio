// SPDX-License-Identifier: Apache-2.0
#include "native_eac3.hpp"
#include "eac3_spectrum.hpp"
#include "eac3_spx.hpp"
#include "../audio_math.hpp"

namespace ooa::eac3 {

void Noise::seed(std::span<const std::uint8_t> frame) noexcept {
    // Match the comparison decoder's deterministic noise sequence on
    // unmodified frames. Seed from the original normalized source, including
    // its substream ID and CRC, at 64 equally spaced prefix boundaries.
    std::uint32_t crc = 1;
    std::size_t position = 0;
    for (std::size_t i = 0; i < state_.size(); ++i) {
        const auto boundary = frame.size() * (i + 1) / state_.size();
        crc = crc32_ieee(frame.subspan(position, boundary - position), crc);
        state_[i] = crc;
        position = boundary;
    }
    index_ = 0;
}

ParseStatus NativePcm::read(std::span<const std::uint8_t> frame, const Header& header,
                            Regions& regions, bool consistent_noise) noexcept {
    if (consistent_noise) noise_.seed(frame);
    return parse_regions(frame, header, regions, this);
}

// Pre-noise replacement uses gain-adjusted PCM. Retain history for every
// full-band coded channel, including frames without an announced transient.
bool NativePcm::apply_transients(const Header& header, const Regions& regions) noexcept {
    const int fbw = fullband_channels(header.acmod);
    for (int ch = 0; ch < fbw; ++ch) {
        auto pcm = std::span(planes_[ch]).first(256 * header.num_blocks);
        if (!transients_[ch].process(pcm, regions.transient[ch + 1])) return false;
    }
    return true;
}

ParseStatus NativePcm::decode(Bits& mantissas, const AudioBlock& block) noexcept {
    Spectrum spectrum;
    const auto status = decode_spectrum(mantissas, block, aht_, noise_, spectrum);
    if (status != ParseStatus::ok) return status;
    apply_spx(block, noise_, spectrum);
    for (unsigned ch = 1; ch <= block.channels; ++ch) {
        auto destination = std::span(planes_[ch - 1]).subspan(256 * block.index).first<256>();
        synthesis_[ch - 1].process(spectrum[ch], block.channel[ch].short_block, destination);
    }
    return ParseStatus::ok;
}

} // namespace ooa::eac3

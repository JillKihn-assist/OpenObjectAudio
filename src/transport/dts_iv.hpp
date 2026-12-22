// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/uhd_framer.hpp"
#include "../dts/xll_buffer.hpp"

#include <ooa/dts_hd_burst.hpp>

namespace ooa::iec {

using Bytes = std::span<const std::uint8_t>;

inline unsigned word(Bytes data, std::size_t pos) {
    return data[pos] | (unsigned{data[pos + 1]} << 8);
}

struct DtsIvHeader {
    unsigned period_bytes{}, pd{};
    bool uhd{}, pause{};

    // A complete eight-byte IEC preamble, before reserving payload space.
    std::string_view parse(Bytes preamble, unsigned pause_channels = 0) noexcept;
};

// The file inspector also verifies the splitting policy of a single OOA
// sender. A receiver follows each sequence's own count and delay factor.
class DtsIvReader {
public:
    enum class Mode { receive, verify_sender };
    explicit DtsIvReader(Mode mode) : mode_(mode) {}

    // Supply one whole period after parsing its preamble. An AU is
    // available on success when pending() is false.
    struct Result {
        std::string_view error{};
        bool sequence_error{}; // Report the first Pa of the AU.
    };
    [[nodiscard]] Result push(const DtsIvHeader& header, Bytes wire, bool resync = false);
    [[nodiscard]] std::string_view finish() const;
    bool pending() const noexcept { return next_ != 0; }
    Bytes payload() const noexcept { return au_; }
    unsigned carrier_rate{}, source_rate{}, channels{}, frames{}, bursts{1}, delay_factor{};
    bool fefe{};

private:
    Mode mode_;
    dts::UhdFramer framer_;
    DtsHdBurstPacker hd_;
    // ExSS 0 has eight logical asset IDs. Track them across physical reorderings.
    std::array<dts::XllBuffer, 8> xll_;
    unsigned xll_active_{}, xll_ready_{};
    std::string_view check_xll(DtsAccessUnitResult& parsed);
    std::vector<std::uint8_t> au_;
    unsigned next_{}, first_size_{}, previous_size_{}, period_bytes_{};
    Result read_hd(const DtsIvHeader& header, Bytes wire, bool resync);
};

} // namespace ooa::iec

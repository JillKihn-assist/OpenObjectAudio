// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_uhd_directory.hpp>

#include <vector>

namespace ooa::dts {

// One raw stream starting at a sync boundary. Resubmit the unconsumed suffix
// after each AU. At EOF call finish until end or error. Reset before reuse.
class Framer {
public:
    struct Result {
        DtsProbeStatus status{};
        std::size_t consumed_bytes{}; // This push, including any saved lookahead.
        std::uint64_t byte_offset{}; // AU start, failing substream/alignment or EOF since reset.
        std::string_view error{};
        // On frame_ready, borrows this framer until the next push, finish or reset.
        std::span<const std::uint8_t> unit{};
    };

    [[nodiscard]] Result push(std::span<const std::uint8_t> bytes);
    [[nodiscard]] Result finish() noexcept;
    // The UHD directory owns the index history. On success its chunk spans
    // borrow this framer's buffer just like Result::unit. Empty input drains.
    [[nodiscard]] Result read_uhd(std::span<const std::uint8_t> bytes,
                                  DtsUhdDirectoryProbe& probe, DtsUhdDirectory& directory);
    void reset() noexcept;

private:
    template<class Probe>
    Result advance(std::span<const std::uint8_t> bytes, bool at_end, Probe inspect);

    std::vector<std::uint8_t> buffer_;
    std::size_t delivered_{}, required_{};
    std::uint64_t offset_{};
    std::string_view failure_{};
    bool closed_{};
};

} // namespace ooa::dts

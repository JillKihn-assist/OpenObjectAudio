// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/mpegh_stream.hpp>

#include <array>
#include <span>
#include <vector>

namespace ooa::mpegh {

struct ObjectPoint {
    double azimuth, elevation, radius, gain;
};
struct ObjectRamp {
    unsigned signal, begin, end;
    ObjectPoint first, last;
};

// A low-delay OAM element binds one object group. Intervals remain on
// the original AU clock so a trim can start halfway through a fade.
class ObjectMetadata {
public:
    static constexpr unsigned max_objects = 28; // LC Level 4 active core signals
    [[nodiscard]] std::string_view configure(std::span<const std::uint8_t> bytes,
        const MpeghObjectMetadata&, unsigned bed_channels, unsigned object_count);
    [[nodiscard]] std::size_t preceding_elements() const noexcept { return preceding_; }
    [[nodiscard]] unsigned count() const noexcept { return count_; }
    [[nodiscard]] std::span<const ObjectRamp> ramps() const noexcept { return ramps_; }

    // Called within the FD parser's bit-error boundary. Defer history
    // updates until all audio elements and AU padding have been read.
    [[nodiscard]] BitReader payload(BitReader&) const;
    void decode(BitReader, bool independent);
    void reset() noexcept;

private:
    using Codes = std::array<int, 5>;
    struct Predictor {
        std::array<Codes, max_objects> values{};
        std::array<bool, 5> fixed{};
        bool initialized{};
    };
    unsigned first_signal_{}, count_{}, step_{}, default_bytes_{};
    std::size_t preceding_{};
    Predictor history_;
    std::vector<ObjectRamp> ramps_;
};

} // namespace ooa::mpegh

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <memory>
#include <span>
#include <string_view>

namespace ooa::mpegh {

// Independent 48 kHz FD channel pair. Only the synthesis overlap spans AUs.
class Cpe {
public:
    Cpe();
    ~Cpe();
    Cpe(Cpe&&) noexcept;
    Cpe& operator=(Cpe&&) noexcept;

    void reset() noexcept;
    // From core_mode[0] through the frame's alignment bits. On error the
    // previous overlap and destination both remain untouched.
    [[nodiscard]] std::string_view decode(BitReader bits, std::span<float, 2048> interleaved);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa::mpegh

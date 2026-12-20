// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>

#include <memory>
#include <span>
#include <string_view>

namespace ooa::mpegh {

// 48 kHz FD channel pair with common or separate sine/KBD windows.
// Each channel retains its own transform history (1024 or 8 x 128).
// Only common windows carry M/S masks.
class Cpe {
public:
    Cpe();
    ~Cpe();
    Cpe(Cpe&&) noexcept;
    Cpe& operator=(Cpe&&) noexcept;

    void reset() noexcept;
    // From core_mode[0] through the alignment bits. Start each sequence
    // with an independent AU. Errors preserve the history and destination.
    [[nodiscard]] std::string_view decode(BitReader bits, std::span<float, 2048> interleaved,
                                          bool independent = true);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa::mpegh

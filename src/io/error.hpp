// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/io.h>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace ooa::io {

struct Failure {
    ooa_status status;
    std::string operation, message;
    std::optional<std::uint64_t> offset;
    std::optional<uint32_t> stage{};
    int32_t detail{};
    std::optional<std::uint64_t> bit{};
};

[[noreturn]] inline void fail(ooa_status status, std::string operation, std::string message,
                              std::optional<std::uint64_t> offset = std::nullopt) {
    throw Failure{status, std::move(operation), std::move(message), offset};
}

} // namespace ooa::io

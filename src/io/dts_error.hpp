// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "error.hpp"
#include "../dts/hd_file.hpp"

namespace ooa::io {

[[noreturn]] inline void dts_failure(const dts::FileError& error, const char* operation) {
    using enum dts::FileError::Kind;
    ooa_status status = OOA_CORRUPT;
    switch (error.kind) {
    case corrupt: break;
    case truncated: status = OOA_TRUNCATED; break;
    case unsupported: status = OOA_UNSUPPORTED; break;
    case io: status = OOA_IO_ERROR; break;
    case backend: status = OOA_DEPENDENCY_ERROR; break;
    case allocation: status = OOA_OUT_OF_MEMORY; break;
    case invalid_argument: status = OOA_INVALID_ARGUMENT; break;
    }
    fail(status, operation, error.what(), error.offset);
}

} // namespace ooa::io

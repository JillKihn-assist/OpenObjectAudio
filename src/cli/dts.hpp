// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "metadata.hpp"
#include <functional>

namespace cli {
bool is_dts_uhd(const std::filesystem::path &path);

// The reader owns each frame for the duration of the callback.
void read_dts_uhd(const ooa_api_v1 &api, const std::filesystem::path &path, uint64_t epoch,
                  const std::function<void(const ooa_frame *, const ooa_frame_info &, json::object)> &consume);
} // namespace cli

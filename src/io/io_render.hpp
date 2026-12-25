// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "error.hpp"
#include <filesystem>
#include <functional>
#include <span>

namespace ooa::io {

using PcmSink = std::function<void(uint32_t, std::span<const uint32_t>, std::span<const float>)>;

void ac4_mix(const std::filesystem::path&, const ooa_io_ac4_mix_config&, const PcmSink&);
void dts_mix(const std::filesystem::path&, const ooa_io_dts_mix_config&, const PcmSink&);
void dts_branch(const ooa_api_v1&, const std::filesystem::path&, const ooa_io_dts_branch_config&, const PcmSink&);

} // namespace ooa::io

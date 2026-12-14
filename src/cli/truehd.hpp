// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "metadata.hpp"

namespace cli {
enum class TruehdSource { other, raw, container };
TruehdSource truehd_source(const std::filesystem::path& input, std::optional<unsigned> stream,
                           bool listing, bool available);
struct TruehdRequest {
    std::string command, input, output, target;
    std::optional<unsigned> stream;
    bool overwrite;
    ooa_truehd_config config;
};
void truehd_consume(const ooa_api_v1& api, const TruehdRequest& request, TruehdSource source);
} // namespace cli

// SPDX-License-Identifier: Apache-2.0
// Raw IAMF files in the CLI: tracks, the mix presentation catalogue, inspect,
// and render through the IAMF adapter and the OAR renderer.
#pragma once
#include "metadata.hpp"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace cli {
struct IamfRequest {
    std::string command, input, output, target;
    std::optional<std::uint32_t> presentation;
    bool overwrite{};
};
// The target names render accepts for IAMF input.
bool iamf_target(const std::string &name);
void iamf_tracks(const std::filesystem::path &input);
void iamf_presentations(const IamfRequest &request);
void iamf_consume(const IamfRequest &request);
json::object iamf_capabilities();
} // namespace cli

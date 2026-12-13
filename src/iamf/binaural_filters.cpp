// SPDX-License-Identifier: Apache-2.0
#include "ooa/binaural_filters.hpp"

namespace ooa {
namespace {
constexpr std::string_view liboar = "liboar a7a5cc890ee088e71ff6dc13628e6e7fe74a1481";
constexpr BinauralFilterSet sets[]{
    {"oar-ambient", "room responses with moderate reflections", liboar,
     "19fb87fdfc0ddb1bb0812e752c33485c689e648e3891ee6d5c6d41cd4705316c", 48000, 8192, 4, 0},
    {"oar-direct", "anechoic head-related responses", liboar,
     "6bf2271c4bba7468bcc59afd5c456b8a9294e488d8916fa3179c1ff6a645e23d", 48000, 256, 4, 1},
    {"oar-reverberant", "room responses with strong reflections", liboar,
     "4251f100d88de8e75d5da63a919dc6c2fad371474ee8a80668911c2ebaa1c679", 48000, 8192, 4, 2},
};
} // namespace

std::span<const BinauralFilterSet> binaural_filter_sets() noexcept { return sets; }

const BinauralFilterSet* find_binaural_filter_set(std::string_view name) noexcept {
    for (const auto& set : sets)
        if (set.name == name) return &set;
    return nullptr;
}

} // namespace ooa

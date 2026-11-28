// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "binding.hpp"
#include <limits>

namespace ooa::adm_detail::allocation {

struct Budget {
    std::size_t limit, used{};
    void charge(const std::string& path, XmlLocation where, std::size_t amount = 1);
};
struct Slot {
    std::vector<std::string> packs;
    std::string channel;
};
using Pack = std::vector<Slot>;
struct Root {
    std::string id;
    const Pack* slots;
    // Unconstrained CHNA-only roots may be instantiated any number of times.
    std::optional<std::size_t> count;
};
struct Input {
    std::string uid, channel, pack;
};
struct Instance {
    std::size_t root;
    // Zero is silence; other values are one-based indices into the input vector.
    std::vector<std::size_t> labels;
    auto operator<=>(const Instance&) const = default;
};

// Roots have unique, sorted IDs. Real inputs are sorted by canonical UID.
std::vector<Instance> solve(const std::vector<Root>& roots, const std::vector<Input>& inputs,
                            std::size_t silence, Budget& budget, const std::string& path, XmlLocation where);

} // namespace ooa::adm_detail::allocation

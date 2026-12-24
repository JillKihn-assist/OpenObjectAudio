// SPDX-License-Identifier: Apache-2.0
#include "../src/cli/truehd_container.hpp"

#include <algorithm>
#include <stdexcept>

namespace {
bool rejects_tail(const char* path) {
    // A short container can fail during indexing or payload delivery.
    try {
        TruehdContainer input(path, {});
        while (!input.next().empty()) {}
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    TruehdContainer first(argv[1], {});
    const auto head = first.next();
    if (head.empty() || !rejects_tail(argv[2])) return 1;
    std::vector<std::uint8_t> tail;
    {
        TruehdContainer second(argv[1], {});
        if (!std::ranges::equal(head, second.next())) return 1;
        const auto bytes = second.next();
        tail.assign(bytes.begin(), bytes.end());
        if (tail.empty() || !second.next().empty()) return 1;
    }
    if (!rejects_tail(argv[2]) || !std::ranges::equal(tail, first.next())) return 1;
    return first.next().empty() ? 0 : 1;
}

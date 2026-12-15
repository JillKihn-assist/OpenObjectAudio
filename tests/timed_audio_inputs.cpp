// SPDX-License-Identifier: Apache-2.0
#include "../src/cli/truehd_container.hpp"

#include <stdexcept>

namespace {
unsigned packets(TruehdContainer& stream) {
    unsigned count = 0;
    while (!stream.next().empty()) ++count;
    return count;
}

bool rejects_tail(TruehdContainer& stream) {
    // Lacing lookahead can encounter the short tail on the first read.
    try {
        packets(stream);
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    // A failing read must not poison another live input on the same thread.
    TruehdContainer good(argv[1], {}), broken(argv[2], {});
    if (!rejects_tail(broken) || packets(good) != 2) return 1;
    // Closing the other input must not hide a truncated final Block.
    TruehdContainer pending(argv[2], {});
    {
        TruehdContainer other(argv[1], {});
        if (packets(other) != 2) return 1;
    }
    return rejects_tail(pending) ? 0 : 1;
}

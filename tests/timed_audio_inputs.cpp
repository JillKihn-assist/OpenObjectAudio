// SPDX-License-Identifier: Apache-2.0
#include "../src/cli/truehd_container.hpp"
extern "C" {
#include <libavutil/log.h>
}

#include <cstdarg>
#include <stdexcept>

namespace {
thread_local bool log_received;

bool host_callback_active() {
    log_received = false;
    av_log(nullptr, AV_LOG_INFO, "Host log probe\n");
    return log_received;
}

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
    av_log_set_callback([](void*, int, const char*, std::va_list) { log_received = true; });
    // Both reads share the host logger and have independent demux state.
    TruehdContainer good(argv[1], {}), broken(argv[2], {});
    if (!rejects_tail(broken) || !host_callback_active()) return 1;
    if (packets(good) != 2 || !host_callback_active()) return 1;
    // Closing the other input must not hide a truncated final Block.
    TruehdContainer pending(argv[2], {});
    {
        TruehdContainer other(argv[1], {});
        if (packets(other) != 2) return 1;
    }
    return rejects_tail(pending) ? 0 : 1;
}

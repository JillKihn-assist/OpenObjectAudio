// SPDX-License-Identifier: Apache-2.0
// Helper pool behind wide PSR motion batches on platforms without Dispatch.
#include "../src/renderers/psr_motion.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using ooa::detail::psr::Workers;

void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "%s\n", what);
        throw std::runtime_error(what);
    }
}

// Every slice runs exactly once per call, and its plain writes are
// visible to the caller when apply returns.
void exactly_once(Workers& pool, unsigned rounds) {
    std::vector<unsigned> seen(8);
    for (unsigned round = 1; round <= rounds; ++round) {
        const std::size_t count = round % 7;
        auto run = [&](std::size_t i) noexcept { seen[i] += round; };
        std::vector<unsigned> before(seen);
        pool.apply(count, run);
        for (std::size_t i = 0; i < seen.size(); ++i)
            require(seen[i] == before[i] + (i < count ? round : 0), "slice count");
    }
}

// With helpers, at least one batch must overlap two slices in time.
void overlaps(Workers& pool) {
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        std::atomic<unsigned> started{};
        std::atomic<bool> overlapped{};
        auto run = [&](std::size_t) noexcept {
            started.fetch_add(1);
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
            while (std::chrono::steady_clock::now() < until) {
                if (started.load() > 1) {
                    overlapped = true;
                    break;
                }
            }
        };
        pool.apply(2, run);
        if (overlapped) return;
    }
    require(false, "no slices ran concurrently");
}

} // namespace

int main() {
    {
        Workers serial(0);
        require(serial.parallelism() == 1, "caller-only pool");
        const auto caller = std::this_thread::get_id();
        bool elsewhere = false;
        auto run = [&](std::size_t) noexcept { elsewhere |= std::this_thread::get_id() != caller; };
        serial.apply(5, run);
        require(!elsewhere, "caller-only pool used another thread");
        exactly_once(serial, 50);
    }
    {
        Workers pool(3);
        require(pool.parallelism() >= 1 && pool.parallelism() <= 4, "helper count");
        exactly_once(pool, 20000);
        if (pool.parallelism() > 1) overlaps(pool);
    }
    {
        // Independent renderers own independent pools on their own workers.
        std::vector<std::thread> hosts;
        std::atomic<unsigned> failures{};
        for (unsigned h = 0; h < 3; ++h) {
            hosts.emplace_back([&] {
                try {
                    Workers pool(2);
                    exactly_once(pool, 5000);
                } catch (...) {
                    ++failures;
                }
            });
        }
        for (auto& host : hosts) host.join();
        require(failures == 0, "concurrent pools");
    }
    // Create and destroy idle pools repeatedly, as renderer resets do.
    for (unsigned i = 0; i < 200; ++i) Workers pool(5);
    std::puts("PSR worker pool: exactly-once slices, overlap and shutdown checked");
}

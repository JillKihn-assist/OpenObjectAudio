// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <thread>
#include <vector>

namespace ooa::detail::psr {

// A small fork-join pool for the renderer worker. Helpers sleep between
// batches and the calling thread takes slices too, so a batch completes
// with however many helpers could be started, including none. Each slice
// writes disjoint powers, and the call returns only once all have finished.
class Workers {
public:
    explicit Workers(unsigned helpers) {
        try {
            threads.reserve(helpers);
            for (unsigned i = 0; i < helpers; ++i) threads.emplace_back([this] { serve(); });
        } catch (...) {
            // Fewer helpers only reduce parallelism.
        }
    }

    Workers(const Workers&) = delete;
    Workers& operator=(const Workers&) = delete;

    ~Workers() {
        {
            const std::lock_guard lock(mutex);
            stop = true;
        }
        wake.notify_all();
        for (auto& thread : threads) thread.join();
    }

    unsigned parallelism() const noexcept { return static_cast<unsigned>(threads.size()) + 1; }

    template<class Run>
    void apply(std::size_t count, Run& run) noexcept {
        std::unique_lock lock(mutex);
        task = {&run, [](void* context, std::size_t i) noexcept { (*static_cast<Run*>(context))(i); }};
        total = count;
        next = 0;
        pending = count;
        wake.notify_all();
        drain(lock);
        finished.wait(lock, [this] { return pending == 0; });
    }

private:
    struct Task {
        void* context{};
        void (*call)(void*, std::size_t) noexcept {};
    };

    // Claim slices under the lock and run them independently.
    void drain(std::unique_lock<std::mutex>& lock) noexcept {
        while (next < total) {
            const auto i = next++;
            const auto current = task;
            lock.unlock();
            current.call(current.context, i);
            lock.lock();
            if (--pending == 0) finished.notify_one();
        }
    }

    void serve() noexcept {
        std::unique_lock lock(mutex);
        // A new helper may first acquire the lock after the caller has
        // published the first batch. Observe unclaimed work directly.
        for (;;) {
            wake.wait(lock, [&] { return stop || next < total; });
            if (stop) return;
            drain(lock);
        }
    }

    std::mutex mutex;
    std::condition_variable wake, finished;
    Task task;
    std::size_t total{}, next{}, pending{};
    bool stop{};
    std::vector<std::thread> threads;
};

} // namespace ooa::detail::psr

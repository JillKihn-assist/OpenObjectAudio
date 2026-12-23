// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_extent.hpp"

#include <span>

#ifdef OOA_PSR_MOTION_GRID
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>
#endif

#ifdef OOA_PSR_DISPATCH
#include <memory>
#ifdef __APPLE__
#include <dispatch/dispatch.h>
#else
#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>
#endif
#endif

namespace ooa::detail::psr {

#if defined(OOA_PSR_DISPATCH) && !defined(__APPLE__)
// A small fork-join pool for the renderer worker. Helpers sleep between
// batches and the calling thread takes slices too, so a batch completes
// with however many helpers could be started, including none. Each slice
// writes disjoint powers, and the call returns only once all have finished.
class Workers {
public:
    explicit Workers(unsigned helpers) noexcept {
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
        ++generation;
        lock.unlock();
        wake.notify_all();
        lock.lock();
        drain(lock);
        finished.wait(lock, [this] { return pending == 0; });
    }

private:
    struct Task {
        void* context{};
        void (*call)(void*, std::size_t) noexcept {};
    };

    // Claim slices under the lock. A helper that wakes after the batch
    // finds none left and waits for the next generation.
    void drain(std::unique_lock<std::mutex>& lock) noexcept {
        while (next < total) {
            const auto i = next++;
            const auto current = task;
            lock.unlock();
            current.call(current.context, i);
            lock.lock();
            if (--pending == 0) finished.notify_all();
        }
    }

    void serve() noexcept {
        std::unique_lock lock(mutex);
        std::uint64_t seen = generation;
        for (;;) {
            wake.wait(lock, [&] { return stop || generation != seen; });
            if (stop) return;
            seen = generation;
            drain(lock);
        }
    }

    std::mutex mutex;
    std::condition_variable wake, finished;
    Task task;
    std::size_t total{}, next{}, pending{};
    std::uint64_t generation{};
    bool stop{};
    std::vector<std::thread> threads;
};
#endif

// Direction power depends only on the projected position and geometry.
// Exclusion, per-object gain and smoothing follow in the caller's order.
class Motion {
    struct Key {
        double azimuth, elevation, width, height, radius, radius_aux;
        bool arc;
        bool operator==(const Key&) const = default;
    };
    struct Entry {
        Key key;
        PsrExtentPower power;
    };

    template<std::size_t Entries = 8>
    struct Cache {
        ExtentScratch scratch;
        std::array<Entry, Entries> entries{};
        unsigned used{}, next{};

        const PsrExtentPower* find(const Key& key) const noexcept {
            for (const auto& entry : std::span(entries).first(used))
                if (entry.key == key) return &entry.power;
            return nullptr;
        }

        const PsrExtentPower& remember(const Key& key, const PsrExtentPower& power) noexcept {
            auto& slot = entries[next];
            slot = {key, power};
            next = (next + 1) % entries.size();
            if (used < entries.size()) ++used;
            return slot.power;
        }

        const PsrExtentPower& compute(std::optional<PsrLayout> layout, const Key& key,
                                      [[maybe_unused]] const auto& lookahead) noexcept {
            const PointSpread spread{0, 0, key.width, key.height};
            const PointRadius radial{0, 0, key.radius, key.radius_aux};
#ifdef OOA_PSR_PAIRED
            if (layout && *layout != PsrLayout::surround_7_1 &&
                key.height > 0 && key.height < 360 && std::abs(key.elevation) < 90) {
                for (unsigned i = 1; i <= scratch.histories.size(); ++i) {
                    const auto other = lookahead(i);
                    if (!other) break;
                    if (std::abs(other->elevation) == 90 || *other == key) continue;
                    const auto turn = std::remainder(other->azimuth - key.azimuth, 360.);
                    if (std::abs(turn) + std::abs(key.elevation - other->elevation) > cell_degrees / 8. ||
                        find(*other)) continue;
                    const auto pair = psr_extent_pair(*layout, Pair{key.azimuth, other->azimuth},
                                                      Pair{key.elevation, other->elevation}, key.arc,
                                                      spread, radial, scratch);
                    remember(*other, pair[1]);
                    return remember(key, pair[0]);
                }
            }
#endif
            return remember(key, psr_extent_power(layout, key.azimuth, key.elevation, key.arc,
                                                  spread, radial, &scratch));
        }
    };

    const std::optional<PsrLayout> layout;
    Cache<> recent;
#ifdef OOA_PSR_DISPATCH
    // A shared-track slice can alternate two independent paths. Match exact
    // keys even after a seek, retry or a change of object order.
    struct Window {
        std::int64_t begin{};
        unsigned count{};
        std::array<Entry, 256> entries{};

        const PsrExtentPower* find(const Key& key, std::int64_t sample) const noexcept {
            const auto index = static_cast<std::uint64_t>(sample) - static_cast<std::uint64_t>(begin);
            return index < count && entries[index].key == key ? &entries[index].power : nullptr;
        }
    };
    struct Batch {
        static constexpr unsigned slice_size = 32;
        std::array<Window, 2> paths;
        unsigned next{};
        std::array<Cache<>, 6> workers;
#ifndef __APPLE__
        // At most one helper per remaining cache, and none beyond the
        // reported hardware threads. Each sample's power depends only on
        // its key, so the number of slices does not change the output.
        Workers pool{std::min(unsigned(std::tuple_size_v<decltype(workers)>) - 1,
                              std::max(1u, std::thread::hardware_concurrency()) - 1)};
#endif

        std::size_t lanes() const noexcept {
#ifdef __APPLE__
            return workers.size();
#else
            return pool.parallelism();
#endif
        }

        // Run slices 0..count-1 synchronously, at most one per cache.
        template<class Run>
        void spread(std::size_t count, Run& run) noexcept {
#ifdef __APPLE__
            dispatch_apply_f(count, DISPATCH_APPLY_AUTO, &run, [](void* context, std::size_t i) {
                (*static_cast<Run*>(context))(i);
            });
#else
            pool.apply(count, run);
#endif
        }

        void integrate(std::optional<PsrLayout> layout, Window& path) noexcept {
            // Only the worker-thread renderer enters this synchronous loop.
            // Contiguous slices keep ray hints local and write disjoint powers.
            const std::size_t slices = std::min({workers.size(), lanes(), std::size_t(path.count / slice_size)});
            auto run = [&](std::size_t i) noexcept {
                auto& cache = workers[i];
                // Split between sample pairs. Only the final slice can have a scalar tail.
                const auto boundary = [&](std::size_t k) { return 2 * ((path.count / 2) * k / slices); };
                const auto first = boundary(i);
                const auto end = (i + 1 == slices) ? path.count : boundary(i + 1);
                for (auto j = first; j < end; ++j) {
                    auto& entry = path.entries[j];
                    const auto* hit = cache.find(entry.key);
                    entry.power = hit ? *hit : cache.compute(layout, entry.key, [&](unsigned distance) -> const Key* {
                        return j + distance < end ? &path.entries[j + distance].key : nullptr;
                    });
                }
            };
            spread(slices, run);
        }
    };
    std::unique_ptr<Batch> batch;

    const PsrExtentPower* sweep(const Key& key, std::int64_t sample, std::int64_t remaining, const auto& ahead) {
        if (batch)
            for (const auto& path : batch->paths)
                if (const auto* hit = path.find(key, sample)) return hit;
        if (remaining < 2 * Batch::slice_size) return nullptr;
        const auto second = ahead(1);
        if (!second || *second == key) return nullptr;
        if (!batch) batch = std::make_unique<Batch>();
        auto& path = batch->paths[batch->next];
        path.entries[0].key = key;
        path.entries[1].key = *second;
        unsigned count = 2;
        while (count < path.entries.size()) {
            const auto next = ahead(count);
            if (!next) break;
            path.entries[count++].key = *next;
        }
        if (count < 2 * Batch::slice_size) {
            path.count = 0;
            return nullptr;
        }
        path.begin = sample;
        path.count = count;
        batch->integrate(layout, path);
        batch->next = (batch->next + 1) % batch->paths.size();
        return &path.entries[0].power;
    }
#endif

#ifdef OOA_PSR_MOTION_GRID
    // OOA-defined approximation, off by default. Integrate only at the
    // corners of a fixed azimuth/elevation grid and interpolate the power
    // bilinearly in between. Corners depend only on position and geometry,
    // so the output stays independent of block boundaries and seeks, but
    // it differs from per-sample integration. On a miss, collect the
    // corners of up to 256 samples ahead and integrate them together.
    static constexpr double grid = OOA_PSR_MOTION_GRID;
    static_assert(grid > 0 && grid <= cell_degrees, "OOA_PSR_MOTION_GRID must be in (0, 15] degrees");

    struct Corner {
        Key key;
        double weight;
    };
    struct Corners {
        std::array<Corner, 4> at;
        unsigned count{};
    };

    static Corners corners(double az, double el, bool fixed_az, bool fixed_el, const auto& key_for) noexcept {
        struct Axis {
            std::array<double, 2> at, weight;
            unsigned count;
        };
        const auto axis = [](double value, bool fixed, double limit) {
            if (fixed) return Axis{{value, value}, {1, 0}, 1};
            const double low = std::floor(value / grid) * grid, high = std::min(limit, low + grid);
            const double t = high > low ? (value - low) / (high - low) : 0;
            return Axis{{low, high}, {1 - t, t}, t > 0 ? 2u : 1u};
        };
        const auto a = axis(az, fixed_az, 360), e = axis(el, fixed_el, 90);
        Corners out;
        for (unsigned i = 0; i < e.count; ++i)
            for (unsigned j = 0; j < a.count; ++j)
                out.at[out.count++] = {key_for(a.at[j], e.at[i]), e.weight[i] * a.weight[j]};
        return out;
    }

    // Open addressing on the key bits. Cleared, not evicted, as described below.
    struct Table {
        static constexpr std::size_t capacity = 2048;
        struct Slot {
            Key key;
            PsrExtentPower power;
            bool used;
        };
        std::vector<Slot> slots = std::vector<Slot>(capacity);
        std::size_t used{};

        static std::size_t hash(const Key& key) noexcept {
            std::uint64_t h = key.arc;
            for (const double v : {key.azimuth, key.elevation, key.width, key.height, key.radius, key.radius_aux})
                h = (h ^ std::bit_cast<std::uint64_t>(v + 0.)) * 0x9e3779b97f4a7c15u;
            return static_cast<std::size_t>(h ^ (h >> 29));
        }
        Slot& probe(const Key& key) noexcept {
            for (auto i = hash(key);; ++i) {
                auto& slot = slots[i % capacity];
                if (!slot.used || slot.key == key) return slot;
            }
        }
        const PsrExtentPower* find(const Key& key) noexcept {
            auto& slot = probe(key);
            return slot.used ? &slot.power : nullptr;
        }
    };
    std::unique_ptr<Table> table;
    std::vector<Table::Slot*> missing;
    PsrExtentPower mixed;
#ifndef OOA_PSR_DISPATCH
    Cache<> corner_cache;
#endif

    const PsrExtentPower& interpolate(const Corners& now, std::int64_t sample, std::int64_t end,
                                      const auto& corners_at) {
        if (!table) table = std::make_unique<Table>();
        const auto known = [&](const Corners& c) {
            for (unsigned i = 0; i < c.count; ++i)
                if (!table->find(c.at[i].key)) return false;
            return true;
        };
        if (!known(now)) {
#ifdef OOA_PSR_DISPATCH
            // Allocate before reserving slots, so a failure leaves no empty entries.
            if (!batch) batch = std::make_unique<Batch>();
#endif
            missing.reserve(Table::capacity / 4 + 4);
            // One look-ahead adds fewer than a quarter of the slots plus one
            // sample's corners. Clearing above a quarter keeps the load at
            // most one half, so every probe terminates quickly.
            if (table->used + 4 > Table::capacity / 4) {
                for (auto& slot : table->slots) slot.used = false;
                table->used = 0;
            }
            missing.clear();
            const auto add = [&](const Corners& c) {
                for (unsigned i = 0; i < c.count; ++i) {
                    auto& slot = table->probe(c.at[i].key);
                    if (slot.used) continue;
                    slot = {c.at[i].key, {}, true};
                    ++table->used;
                    missing.push_back(&slot);
                }
            };
            add(now);
            for (std::int64_t d = 1; d < 256 && d < end - sample && missing.size() < Table::capacity / 4; ++d) {
                const auto next = corners_at(sample + d);
                if (!next) break; // Report an invalid direction only when it is due.
                add(*next);
            }
            const auto solve = [&](Cache<>& cache, Table::Slot& slot) {
                const auto& key = slot.key;
                slot.power = psr_extent_power(layout, key.azimuth, key.elevation, key.arc,
                                              PointSpread{0, 0, key.width, key.height},
                                              PointRadius{0, 0, key.radius, key.radius_aux}, &cache.scratch);
            };
#ifdef OOA_PSR_DISPATCH
            const std::size_t slices = std::min({batch->workers.size(), batch->lanes(), missing.size()});
            auto run = [&](std::size_t i) noexcept {
                for (auto j = missing.size() * i / slices; j < missing.size() * (i + 1) / slices; ++j)
                    solve(batch->workers[i], *missing[j]);
            };
            batch->spread(slices, run);
#else
            for (auto* slot : missing) solve(corner_cache, *slot);
#endif
        }
        mixed = {};
        for (unsigned i = 0; i < now.count; ++i) {
            const auto& power = *table->find(now.at[i].key);
            mixed.scale_radius = power.scale_radius;
            for (unsigned k = 0; k < mixed.power.size(); ++k) mixed.power[k] += now.at[i].weight * power.power[k];
        }
        return mixed;
    }
#endif

public:
    explicit Motion(std::optional<PsrLayout> target) : layout(target) {}

    const PsrExtentPower& get(double az, double el, bool arc, PointSpread spread,
                              PointRadius radial, std::int64_t sample, std::int64_t end, const auto& angles_at) {
        // At full aperture the grid is independent of that axis. At the
        // listener, or for a full sphere, it is independent of both.
        const bool uniform = radial.radius == 0 && radial.radius_aux == 0;
        const bool sphere = arc && spread.second == 360;
        const auto key_for = [&](double a, double e) {
            return Key{uniform || sphere || spread.first == 360 ? 0 : a,
                       uniform || spread.second == 360 ? 0 : e,
                       uniform || sphere ? 0 : spread.first, uniform ? 0 : spread.second,
                       radial.radius, radial.radius_aux, arc};
        };
#ifdef OOA_PSR_MOTION_GRID
        const bool fixed_az = uniform || sphere || spread.first == 360, fixed_el = uniform || spread.second == 360;
        return interpolate(corners(az, el, fixed_az, fixed_el, key_for), sample, end,
                           [&](std::int64_t at) -> std::optional<Corners> {
                               const auto angles = angles_at(at);
                               if (!angles) return {};
                               return corners(angles->first, angles->second, fixed_az, fixed_el, key_for);
                           });
#else
        const Key key = key_for(az, el);
        if (const auto* hit = recent.find(key)) return *hit;
        const auto ahead = [&](unsigned distance) -> std::optional<Key> {
            if (distance >= end - sample) return {};
            const auto angles = angles_at(sample + distance);
            if (!angles) return {}; // Report an invalid direction only when it is due.
            return key_for(angles->first, angles->second);
        };
#ifdef OOA_PSR_DISPATCH
        // Amortize scheduling over at least two slices and roughly 512
        // grid rays per sample. Keep points and narrow spreads serial.
        const double rows = arc ? key.height * bearings.size() / ring_degrees : key.height / cell_degrees;
        if (key.width * rows >= 512 * cell_degrees)
            if (const auto* hit = sweep(key, sample, end - sample, ahead)) return *hit;
#endif
        return recent.compute(layout, key, ahead);
#endif
    }
};

} // namespace ooa::detail::psr

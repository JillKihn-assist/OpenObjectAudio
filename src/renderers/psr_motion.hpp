// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "psr_extent.hpp"

#include <span>

#ifdef OOA_PSR_DISPATCH
#include <dispatch/dispatch.h>
#include <memory>
#endif

namespace ooa::detail::psr {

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

    struct Cache {
        ExtentScratch scratch;
        std::array<Entry, 8> entries{};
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
    Cache recent;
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
        std::array<Cache, 6> workers;

        void integrate(std::optional<PsrLayout> layout, Window& path) noexcept {
            // Only the worker-thread renderer enters this synchronous loop.
            // Contiguous slices keep ray hints local and write disjoint powers.
            const std::size_t slices = std::min(workers.size(), std::size_t(path.count / slice_size));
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
            dispatch_apply_f(slices, DISPATCH_APPLY_AUTO, &run, [](void* context, std::size_t i) {
                (*static_cast<decltype(run)*>(context))(i);
            });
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
    }
};

} // namespace ooa::detail::psr

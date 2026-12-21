// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/scene_frame.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace ooa::detail {

// BS.2127-1 §§7.3.9–11. The qualified layouts use one or two planes,
// with the lowest at z=0. Gain and the direct/diffuse split follow panning.
class AllocentricPanner {
public:
    struct Position {
        std::string_view name;
        double x, y, z;
    };

private:
    // §11.2 tables 5–8 and 13–14 share the coordinates of common labels.
    // The extra top-side and wide pairs of the OOA layouts use table 12.
    static constexpr Position positions[]{
        {"M+030", -1, 1, 0}, {"M-030", 1, 1, 0}, {"M+000", 0, 1, 0},
        {"M+060", -1, 0.414214, 0}, {"M-060", 1, 0.414214, 0},
        {"M+090", -1, 0, 0}, {"M-090", 1, 0, 0},
        {"M+110", -1, -1, 0}, {"M-110", 1, -1, 0},
        {"M+135", -1, -1, 0}, {"M-135", 1, -1, 0},
        {"U+030", -1, 1, 1}, {"U-030", 1, 1, 1},
        {"U+045", -1, 1, 1}, {"U-045", 1, 1, 1},
        {"U+090", -1, 0, 1}, {"U-090", 1, 0, 1},
        {"U+110", -1, -1, 1}, {"U-110", 1, -1, 1},
        {"U+135", -1, -1, 1}, {"U-135", 1, -1, 1},
    };

    // A cosine lobe reaches zero at its immediate neighbours. With no
    // neighbour on one side, the gain stays at one out to the wall.
    struct Axis {
        double centre{}, lower{}, upper{};
        bool operator==(const Axis&) const noexcept = default;

        void connect(Axis& other) noexcept {
            Axis& left = centre < other.centre ? *this : other;
            Axis& right = centre < other.centre ? other : *this;
            const double slope = 1.0 / (right.centre - left.centre);
            left.upper = std::max(left.upper, slope);
            right.lower = std::max(right.lower, slope);
        }

        double gain(double value) const noexcept {
            const double t = std::abs(value - centre) * (value < centre ? lower : upper);
            return t == 0 ? 1.0 : t >= 1 ? 0.0 : std::cos(t * (std::numbers::pi / 2));
        }
    };

    struct Speaker {
        std::size_t channel{};
        Axis x, y, z;

        double point(double px, double py, double pz) const noexcept {
            return x.gain(px) * y.gain(py) * z.gain(pz);
        }
    };

    std::array<Speaker, std::size(positions)> speakers_{};
    std::size_t count_{};
    bool has_depth_{}, has_height_{};

    static double scale(double size) noexcept {
        if (size <= 0.2) return 0.3 * (size / 0.2);
        if (size <= 0.5) return 0.3 + (size - 0.2) * (0.7 / 0.3);
        if (size <= 0.75) return 1.0 + (size - 0.5) * 3.2;
        return 1.8 + (size - 0.75) * 4.0;
    }

    double effective_size(double x, double y, double z) const noexcept {
        if (!has_depth_ && !has_height_) return x;
        if (x < y) std::swap(x, y);
        if (!has_height_) return (3 * x + y) / 4;
        if (y < z) std::swap(y, z);
        if (x < y) std::swap(x, y);
        return (6 * x + 2 * y + z) / 9;
    }

    // §7.3.11.5. As in the ITU reference renderer, the transition is
    // at max(2s, 0.4). Combine the cubes of h before taking the mean.
    double inside_weight(double x, double y, double z, double sx, double sy, double sz) const noexcept {
        // After zone exclusion the speakers can share a vertical plane.
        // IAR counts varying axes for the boundary fade, while the presence
        // of heights still determines the effective size above.
        const unsigned dimensions = 1u + has_depth_ + has_height_;
        double distance = 1 - std::abs(x);
        if (dimensions >= 2) distance = std::min(distance, 1 - std::abs(y));
        if (dimensions == 3) distance = std::min(distance, 1 - z);
        const auto cube = [distance](double s) {
            const double edge = std::max(2 * s, 0.4);
            return distance >= edge ? edge * edge * edge / (0.32 * s)
                                    : distance * distance * distance / 0.32;
        };
        if (dimensions == 1) return cube(sx);
        if (dimensions == 2) return std::sqrt(cube(sx) * cube(sy));
        return std::cbrt(cube(sx) * cube(sy) * cube(sz));
    }

    struct Sum {
        double inside, faces;
    };

    // A separable 40 x 40 x 20 grid needs just 100 terms per speaker.
    // The vertical cosine depends on virtual-source height.
    enum Direction { horizontal, vertical };
    template <Direction direction>
    struct Grid {
        static constexpr std::size_t N = direction == vertical ? 20 : 40;
        static constexpr double minimum_size = 2.0 / (N - 1);
        std::array<double, N> weights;

        static double position(std::size_t i) noexcept {
            const double fraction = static_cast<double>(i) / (N - 1);
            return direction == vertical ? fraction : 2 * fraction - 1;
        }

        Grid(double centre, double size) noexcept {
            for (std::size_t i = 0; i < N; ++i) {
                const double p = position(i);
                const double u = (direction == vertical ? 1.5 : 0.75) * (p - centre) / size;
                const double square = u * u;
                weights[i] = std::pow(10.0, -std::min(square * square, 6.5));
                if constexpr (direction == vertical) weights[i] *= std::cos(p * (3 * std::numbers::pi / 7));
            }
        }

        // A plane shares its z lobe, a row its y lobe. Several rows may
        // also share the same x balance. Integrate each distinct lobe once.
        struct Entry { const Axis* axis; Sum sum; };
        std::array<Entry, std::size(positions)> cached;
        std::size_t used{};

        Sum sum(const Axis& axis, double power) noexcept {
            for (const auto& entry : std::span(cached).first(used))
                if (*entry.axis == axis) return entry.sum;
            const auto term = [&](std::size_t i) {
                return std::pow(weights[i] * axis.gain(position(i)), power);
            };
            const double faces = term(0) + term(N - 1);
            double total = faces;
            for (std::size_t i = 1; i < N - 1; ++i) total += term(i);
            constexpr double floor = 3.162277660168379e-7; // 10^-6.5
            const Sum value{total < floor ? 0.0 : total, faces};
            cached[used++] = {&axis, value};
            return value;
        }
    };

    static double scale_to_unit(double power) noexcept {
        const double length = std::sqrt(power);
        return length > 1e-5 ? 1 / length : 0.0;
    }

public:
    // Add each directional channel once in the panner layout's index space.
    Position add(std::size_t channel, std::string_view name) {
        const auto it = std::ranges::find(positions, name, &Position::name);
        if (it == std::end(positions)) throw std::invalid_argument("Unknown allocentric loudspeaker");
        Speaker next{channel, {it->x}, {it->y}, {it->z}};
        if (count_) {
            has_depth_ |= it->y != speakers_[0].y.centre;
            has_height_ |= it->z != speakers_[0].z.centre;
        }
        for (auto& other : std::span(speakers_).first(count_)) {
            if (next.z.centre != other.z.centre) {
                next.z.connect(other.z);
            } else if (next.y.centre != other.y.centre) {
                next.y.connect(other.y);
            } else {
                next.x.connect(other.x);
            }
        }
        speakers_[count_++] = next;
        return *it;
    }

    void gains(const AdmCartesianState& state, std::span<double> out) const noexcept {
        std::ranges::fill(out, 0.0);
        const auto speakers = std::span(speakers_).first(count_);
        // §7.3.2 and §7.3.11.3 note 2. Below the lowest layer the point
        // gains also equal those on that layer.
        const double x = std::clamp(state.x, -1.0, 1.0);
        const double y = std::clamp(state.y, -1.0, 1.0);
        const double z = std::clamp(state.z, 0.0, 1.0);
        const auto& e = state.extent;
        if (e.width == 0 && e.height == 0 && e.depth == 0) {
            for (const auto& s : speakers) out[s.channel] = s.point(x, y, z);
            return;
        }

        // BS.2076-3 table A1-18 defines the axis of each size parameter.
        const double sx = std::max(scale(e.width), Grid<horizontal>::minimum_size);
        const double sy = std::max(scale(e.depth), Grid<horizontal>::minimum_size);
        const double sz = std::max(scale(e.height), Grid<vertical>::minimum_size);
        const double size = effective_size(sx, sy, sz);
        const double power = 6 - 4 * std::max(size - 0.5, 0.0) / 2.3;
        Grid<horizontal> gx(x, sx), gy(y, sy);
        Grid<vertical> gz(z, sz);
        std::array<double, std::size(positions)> faces;
        double inside_power = 0;
        for (std::size_t i = 0; i < count_; ++i) {
            const auto& s = speakers[i];
            const auto a = gx.sum(s.x, power), b = gy.sum(s.y, power), c = gz.sum(s.z, power);
            const auto inside = a.inside * b.inside * c.inside;
            inside_power += inside * inside;
            out[s.channel] = inside;
            // IAR's extent response uses the raw sum on all six grid faces,
            // including z=0. Dimensionality affects effective size and fade.
            faces[i] = a.faces * b.inside * c.inside + b.faces * a.inside * c.inside +
                       c.faces * a.inside * b.inside;
        }
        const double mix = inside_weight(x, y, z, sx, sy, sz) * scale_to_unit(inside_power);
        double extent_power = 0;
        for (std::size_t i = 0; i < count_; ++i) {
            auto& gain = out[speakers[i].channel];
            gain = std::pow(faces[i] + mix * gain, 1 / power);
            extent_power += gain * gain;
        }
        const double extent_scale = scale_to_unit(extent_power);
        constexpr double fade = 0.2;
        if (size >= fade) {
            for (auto& gain : out) gain *= extent_scale;
            return;
        }
        const double angle = (size / fade) * (std::numbers::pi / 2);
        const double alpha = std::cos(angle), beta = std::sin(angle) * extent_scale;
        double total_power = 0;
        for (const auto& s : speakers) {
            auto& gain = out[s.channel];
            gain = alpha * s.point(x, y, z) + beta * gain;
            total_power += gain * gain;
        }
        const double total_scale = scale_to_unit(total_power);
        for (auto& gain : out) gain *= total_scale;
    }
};

} // namespace ooa::detail

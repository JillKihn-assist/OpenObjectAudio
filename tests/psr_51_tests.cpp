// SPDX-License-Identifier: Apache-2.0
#include "../src/renderers/psr_51.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <stdexcept>

namespace {

using Gains = std::array<double, 6>;
constexpr double rad = std::numbers::pi / 180;
const double near_gain = std::pow(10., -0.4576 / 20);
const double far_gain = std::pow(10., -10. / 20);

void expect(double azimuth, double elevation, Gains expected) {
    const auto actual = ooa::detail::psr_51_gains(azimuth, elevation);
    double length = 0;
    for (double g : expected) length = std::hypot(length, g);
    for (unsigned i = 0; i < expected.size(); ++i) {
        const double target = expected[i] / length;
        if (!(std::abs(actual[i] - target) < 2e-12)) {
            std::fprintf(stderr, "(%.12g, %.12g) channel %u got %.16g, expected %.16g\n",
                         azimuth, elevation, i, actual[i], target);
            throw std::runtime_error("PSR 5.1 gain");
        }
    }
}

void horizontal() {
    // The two equatorial gains are proportional to the sines of the
    // angular distances from the opposite ends of the speaker arc.
    struct Arc {
        int start, end;
        unsigned first, second;
    };
    for (const auto [start, end, i, j] : {
             Arc{-110, -30, 5, 1}, Arc{-30, 0, 1, 2}, Arc{0, 30, 2, 0}, Arc{30, 110, 0, 4}, Arc{110, 250, 4, 5}}) {
        for (double a = start; a <= end; a += 0.5) {
            Gains expected{};
            expected[i] = std::sin((end - a) * rad);
            expected[j] = std::sin((a - start) * rad);
            expect(a > 180 ? a - 360 : a, 0, expected);
        }
    }
}

void virtual_speakers() {
    for (double elevation : {-45., 45.}) {
        expect(45, elevation, {1, 0, 0, 0, 0, 0});
        expect(-45, elevation, {0, 1, 0, 0, 0, 0});
        expect(135, elevation, {0, 0, 0, 0, near_gain, far_gain});
        expect(-135, elevation, {0, 0, 0, 0, far_gain, near_gain});
    }
    for (double elevation : {-90., 90.})
        for (double azimuth : {-180., -127., 0., 45., 180.})
            expect(azimuth, elevation, {1, 1, 0, 0, near_gain + far_gain, near_gain + far_gain});
}

void check_ray(double x, double y, double z, Gains expected) {
    const double a = std::atan2(y, x) / rad;
    const double e = std::atan2(z, std::hypot(x, y)) / rad;
    for (double elevation : {e, -e}) {
        expect(a, elevation, expected);
        expect(-a, elevation, {expected[1], expected[0], expected[2], 0, expected[5], expected[4]});
    }
}

void triangular_faces() {
    // Construct rays as weighted physical and virtual speaker directions.
    const double x = std::cos(110 * rad), y = std::sin(110 * rad), h = std::sin(45 * rad);
    check_ray(3 + 2 * std::cos(30 * rad) + .5, 1.5, h, {3, 0, 3, 0, 0, 0}); // C L front-left
    check_ray(3 + 1.5, .5, 3 * h, {2, 1, 3, 0, 0, 0}); // C and both front virtual speakers
    check_ray(2 * std::cos(30 * rad) + 3 * x + .5, 1.5 + 3 * y, h, {3, 0, 0, 0, 3, 0}); // L Ls front-left
    check_ray(2 * x - 1, 2 * y + 2, 4 * h, {1, 0, 0, 0, 2 + 3 * near_gain, 3 * far_gain}); // Ls and left pair
}

void quadrilateral(bool rear, double row_a, double row_b) {
    // The rear and polar patches each have two parallel rows. At fixed
    // row totals, lateral position constrains the two left gains:
    // width * left_a + 0.5 * left_b = s. The two extreme solutions
    // (one zero gain each) are the two triangle contributions.
    const double width = rear ? std::sin(110 * rad) : .5;
    const double x = (rear ? std::cos(110 * rad) : .5) * row_a - .5 * row_b;
    const double z = (rear ? row_b : row_a + row_b) * std::sin(45 * rad);
    const double span = width * row_a + .5 * row_b;
    const auto sample = [&](double s) {
        const double lo = std::max(0., 2 * (s - width * row_a));
        const double hi = std::min(row_b, 2 * s);
        const double bl = .5 * (lo + hi), br = row_b - bl;
        const double al = (s - .5 * bl) / width, ar = row_a - al;
        const double ls = near_gain * bl + far_gain * br, rs = far_gain * bl + near_gain * br;
        const Gains expected = rear ? Gains{0, 0, 0, 0, al + ls, ar + rs} : Gains{al, ar, 0, 0, ls, rs};
        check_ray(x, 2 * s - span, z, expected);
    };
    for (double s : {0., .13 * span, .5 * span, .79 * span, span}) sample(s);
    // Near a diagonal, roundoff can admit triangles on both sides. The
    // solution from the other diagonal split must retain its full weight.
    for (double diagonal : {width * row_a, .5 * row_b})
        for (int i = -12; i <= 12; ++i) sample(diagonal + i * 1e-13 * span);
}

} // namespace

int main() {
    try {
        horizontal();
        virtual_speakers();
        triangular_faces();
        for (bool rear : {false, true}) {
            quadrilateral(rear, 1, 3);
            quadrilateral(rear, 2, 1);
            quadrilateral(rear, 1, rear ? 2 * std::sin(110 * rad) : 1);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}

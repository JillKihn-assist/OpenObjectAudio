// SPDX-License-Identifier: Apache-2.0
#include "../src/renderers/psr_motion.hpp"

#include <cmath>
#include <stdexcept>

int main() {
    using namespace ooa;
    constexpr auto layout = detail::PsrLayout::surround_7_1_4;
    detail::psr::Motion motion(layout);
    const PointRadius radius{0, 1, .5, 2};
    const auto render = [&](double az, double el, bool arc, PointSpread spread) {
        return motion.get(az, el, arc, spread, radius, 0, 1,
                          [](std::int64_t) -> std::optional<std::pair<double, double>> { return {}; });
    };
    const auto exact = [&](double az, double el, bool arc, PointSpread spread) {
        return detail::psr_extent_power(layout, az, el, arc, spread, radius).power;
    };
    for (const auto spread : {PointSpread{}, PointSpread{0, 1, 54, 27}}) {
        if (render(37, -26, false, spread).power != exact(37, -26, false, spread))
            throw std::runtime_error("grid changed a point or narrow spread");
    }

    // On a 7° grid the outer cells run from 175° to 180° and 84° to 90°.
    // Evaluate the four corners independently, including radial attenuation.
    constexpr PointSpread wide{0, 1, 354, 354};
    for (bool arc : {false, true}) {
        for (double a : {-1., 1.}) {
            for (double e : {-1., 1.}) {
                const auto inner = exact(a * 175, e * 84, arc, wide);
                const auto seam = exact(a * 180, e * 84, arc, wide);
                const auto pole = exact(a * 175, e * 90, arc, wide);
                const auto corner = exact(a * 180, e * 90, arc, wide);
                const auto actual = render(a * 179, e * 89, arc, wide);
                if (actual.power[3] != 0 || actual.scale_radius != 1)
                    throw std::runtime_error("grid changed LFE or distance scaling");
                for (std::size_t i = 0; i < actual.power.size(); ++i) {
                    const auto expected = (inner[i] + 4 * seam[i] + 5 * pole[i] + 20 * corner[i]) / 30;
                    if (!(std::abs(actual.power[i] - expected) < 2e-12))
                        throw std::runtime_error("PSR grid boundary interpolation");
                }
            }
        }
    }
}

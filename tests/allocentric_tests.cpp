// SPDX-License-Identifier: Apache-2.0
#include "../src/renderers/allocentric.hpp"

#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <numbers>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using Layout = std::initializer_list<std::string_view>;
const Layout stereo{"M+030", "M-030"};
const Layout five{"M+030", "M-030", "M+000", "LFE1", "M+110", "M-110"};
const Layout seven_four{"M+030", "M-030", "M+000", "LFE1", "M+090", "M-090", "M+135", "M-135",
                        "U+045", "U-045", "U+135", "U-135"};
const Layout nine_six{"M+030", "M-030", "M+000", "LFE1", "M+090", "M-090", "M+135", "M-135",
                      "M+060", "M-060", "U+045", "U-045", "U+090", "U-090", "U+135", "U-135"};

void expect(Layout labels, ooa::AdmCartesianState source, std::initializer_list<double> expected) {
    if (labels.size() != expected.size()) throw std::runtime_error("reference layout size");
    for (bool reverse : {false, true}) {
        ooa::detail::AllocentricPanner panner;
        std::vector<double> gains(labels.size(), -1);
        for (std::size_t i = 0; i < labels.size(); ++i) {
            const auto label = labels.begin()[i];
            if (label != "LFE1") panner.add(reverse ? labels.size() - 1 - i : i, label);
        }
        panner.gains(source, gains);
        double power = 0;
        for (std::size_t i = 0; i < labels.size(); ++i) {
            const auto value = gains[reverse ? labels.size() - 1 - i : i];
            const auto reference = expected.begin()[i];
            if (!(std::abs(value - reference) < 1e-11)) {
                std::fprintf(stderr, "%zu speakers, (%g, %g, %g), %s: %.14g, expected %.14g\n",
                             labels.size(), source.x, source.y, source.z, labels.begin()[i].data(),
                             value, reference);
                throw std::runtime_error("allocentric gain mismatch");
            }
            power += value * value;
        }
        if (!(std::abs(power - 1) < 1e-12)) throw std::runtime_error("allocentric gain power");
    }
}

void point_sources() {
    const double half = std::sqrt(0.5);
    const double near = std::cos(std::numbers::pi / 8), far = std::sin(std::numbers::pi / 8);
    expect(stereo, {0.5, -1, 1}, {far, near});
    expect(five, {0, 0, 0}, {0, 0, half, 0, 0.5, 0.5});
    expect(seven_four, {-2, -3, -1}, {0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0});
    // The lower plane has side speakers and a centre. The upper plane
    // spans the full room on both axes, giving different pair balances.
    expect(seven_four, {0.5, 0.5, 0.5},
           {0, half / 2, half / 2, 0, far / 2, near / 2, 0, 0,
            half * near * far, half * near * near, half * far * far, half * far * near});
    expect(nine_six, {-1, 0.207107, 0}, {0, 0, 0, 0, half, 0, 0, 0, half, 0, 0, 0, 0, 0, 0, 0});
    expect(nine_six, {1, 0, 2}, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0});
}

void extended_sources() {
    // ITU BS.2127 §1 reference IAR, objectbased.allo_extent.get_gains.
    // Reference arguments are (width, depth, height) in X,Y,Z order.
    expect(stereo, {2, -0.4, 0, 1, {0.2, 0.2, 0.2}}, {0.1169311072746, 0.9931400284711});
    expect(five, {0.1, -0.25, 0.7, 1, {0.32, 0.24, 0.6}},
           {0.176558680025, 0.2745830470999, 0.5276943621557, 0, 0.5194764956241, 0.5874640528547});
    // Short extent in the point crossfade, below the lowest layer.
    expect(seven_four, {-0.125, 0.375, -0.5, 1, {0.04, 0.05, 0.025}},
           {0.1111270955404, 4.509028599011e-8, 0.5468956040941, 0, 0.6410721905912, 0.5268609050877,
            6.269419216409e-8, 5.161186766986e-8, 1.257238639779e-8, 1.034999129359e-8,
            6.693252514885e-9, 5.510099917629e-9});
    expect(seven_four, {0.125, 0.25, 0.75, 1, {0, 0.75, 0}},
           {1.647037677682e-7, 0.06716063401361, 0.3302665798403, 0, 0.5061534452431, 0.6171442898588,
            2.493769507451e-7, 3.040610759862e-7, 0.2632787597115, 0.321011315292,
            0.1759595278423, 0.2145444605281});
    expect(seven_four, {0.125, 0.25, 0.75, 1, {0, 0, 0.5}},
           {8.378187804735e-8, 0.05187829887151, 0.2546803478662, 0, 0.193828596923, 0.2366913375769,
            0.09921320456735, 0.1211529488791, 0.4444223969168, 0.5427007843281,
            0.3596882544958, 0.4392287589075});
    expect(seven_four, {0.25, -1, 0.625, 1, {1, 1, 1}},
           {0.2524495010131, 0.2565657286761, 0.2907286866139, 0, 0.400566628809, 0.4053797543308,
            0.3735218496273, 0.377248848151, 0.1978012347556, 0.200869941208,
            0.2217857826103, 0.2250232811293});
}

} // namespace

int main() {
    try {
        point_sources();
        extended_sources();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}

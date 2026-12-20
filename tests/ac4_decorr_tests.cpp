// SPDX-License-Identifier: Apache-2.0
#include "../src/ac4/ajoc_decorr.hpp"

#include <cmath>
#include <iostream>

namespace {
using Sample = std::complex<double>;
using Bands = std::array<Sample, 64>;

// Part 1 Pseudocode 111, evaluated separately in decimal arithmetic at
// t=95 with input i^t from rest. Rows are D0, D2, D1 and columns k0..k2.
constexpr Sample reference[3][3]{
    {{-0.96402460511909416, -0.27625709690849215}, {-0.99846217407497717, 0.055436412805308394},
     {-0.98946789677811076, 0.14475248269201479}},
    {{0.25925439904558484, 0.96715776769279993}, {0.86193605094701919, -0.50701245278167473},
     {0.9997426531578999, 0.022685401843544277}},
    {{0.91952949436859943, 0.39546397333558686}, {-0.32858989003018202, 0.94449909376409213},
     {-0.32567009777480127, 0.94548346757228729}},
};

// Closed-form envelope after a single pulse at t=0. The peak decays
// geometrically, so its smoothed excess is a finite geometric sum.
double attenuation(double energy, unsigned t) {
    if (!t) return 1;
    constexpr double alpha = 0.76592833836465;
    const double smooth = 0.25 * energy * std::pow(0.75, t);
    const double excess = 0.25 * energy * alpha * (std::pow(alpha, t) - std::pow(0.75, t)) / (alpha - 0.75);
    return smooth / (1.5 * (excess + 1e-9));
}

bool measure(unsigned d) {
    // A low-level complex pulse exposes the energy floor and the
    // boundaries of the 15 parameter bands in Table 197.
    constexpr unsigned edges[]{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 14, 18, 23, 35, 64};
    Bands pulse{};
    for (unsigned sb = 0; sb < 64; ++sb) pulse[sb] = 1e-6 * Sample{1. + sb, 64. - sb};
    ooa::ac4::AjocDecorr continuous, transient;
    constexpr Sample i{0, 1};
    Sample phase{1};
    Bands tone{}, previous{};
    for (unsigned t = 0; t < 96; ++t) {
        tone.fill(phase);
        phase *= i;
        continuous.process(d, tone);
        Bands actual = t == 0 ? pulse : Bands{};
        transient.process(d, actual);
        for (unsigned pb = 0; pb < 15; ++pb) {
            double energy{};
            for (unsigned sb = edges[pb]; sb < edges[pb + 1]; ++sb) energy += std::norm(pulse[sb]);
            const double gain = attenuation(energy, t);
            for (unsigned sb = edges[pb]; sb < edges[pb + 1]; ++sb) {
                // The constant-power tone passes at unity gain. Subtract
                // its rotated previous output to isolate the raw impulse.
                const auto impulse = tone[sb] - i * previous[sb];
                const auto region = sb < 7 ? 0 : sb < 23 ? 1 : 2;
                constexpr unsigned delay[]{7, 10, 12};
                const bool onset_ok = t < delay[region] ? tone[sb] == Sample{}
                                                        : t > delay[region] || tone[sb] != Sample{};
                const bool phase_ok = t != 95 || std::abs(tone[sb] - reference[d % 3][region]) < 2e-14;
                const bool pulse_ok = std::abs(actual[sb] / pulse[sb] - gain * impulse) < 2e-14;
                if (!onset_ok || !phase_ok || !pulse_ok) {
                    std::cerr << "A-JOC decorrelator " << d << ", slot " << t << ", subband " << sb
                              << ", tone " << tone[sb] << ", transient " << actual[sb] << '\n';
                    return false;
                }
            }
        }
        previous = tone;
    }
    return true;
}
} // namespace

int main() {
    for (unsigned d = 0; d < 7; ++d)
        if (!measure(d)) return 1;
}

// SPDX-License-Identifier: Apache-2.0
#include <ear/bs2051.hpp>
#include <ear/exceptions.hpp>
#include <ear/gain_calculators.hpp>

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
const auto ignore_warnings = [](const ear::Warning&) {};

void close(const std::vector<double>& actual,
           const std::vector<double>& expected, const char* message) {
    if (actual.size() != expected.size()) throw std::runtime_error(message);
    for (std::size_t i = 0; i < actual.size(); ++i) {
        if (!(std::abs(actual[i] - expected[i]) <= 1e-12)) {
            std::cerr << "channel " << i << " expected " << expected[i]
                      << ", got " << actual[i] << '\n';
            throw std::runtime_error(message);
        }
    }
}

template <typename Error>
void expect_error(ear::GainCalculatorDirectSpeakers& calculator,
                  const ear::DirectSpeakersTypeMetadata& metadata,
                  std::vector<double>& gains, const char* message) {
    try {
        calculator.calculate(metadata, gains, ignore_warnings);
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(message);
}

void closest_polar_bound_uses_nominal_position() {
    auto layout = ear::getLayout("0+5+0");
    for (auto& channel : layout.channels()) {
        if (channel.name() == "M+110") channel.polarPosition({100, 0, 1});
    }
    ear::GainCalculatorDirectSpeakers calculator(layout);
    ear::PolarSpeakerPosition position{68, 0, 1};
    position.azimuthMin = 30;
    position.azimuthMax = 110;
    ear::DirectSpeakersTypeMetadata metadata;
    metadata.position = position;
    std::vector<double> gains(layout.channels().size());
    calculator.calculate(metadata, gains, ignore_warnings);
    // In nominal geometry, M+030 is 38 degrees away and M+110 is 42 away.
    close(gains, {1, 0, 0, 0, 0, 0}, "closest nominal speaker within polar bounds");
}

void urn_lfe_uses_lfe_routing_without_frequency() {
    auto stereo = ear::getLayout("0+2+0");
    ear::GainCalculatorDirectSpeakers stereo_calculator(stereo);
    auto surround = ear::getLayout("0+5+0");
    ear::GainCalculatorDirectSpeakers surround_calculator(surround);
    ear::DirectSpeakersTypeMetadata metadata;
    metadata.position = ear::PolarSpeakerPosition{30, 0, 1};
    std::vector<double> stereo_gains(stereo.channels().size());
    std::vector<double> surround_gains(surround.channels().size());
    for (const char* label : {"LFE", "urn:itu:bs:2051:0:speaker:LFE"}) {
        metadata.speakerLabels = {label};
        stereo_calculator.calculate(metadata, stereo_gains, ignore_warnings);
        close(stereo_gains, {0, 0}, "LFE stays silent in a layout without LFE");
        surround_calculator.calculate(metadata, surround_gains, ignore_warnings);
        close(surround_gains, {0, 0, 0, 1, 0, 0}, "LFE reaches the LFE channel");
    }
}

void point_source_fallback_requires_direction() {
    auto layout = ear::getLayout("0+2+0");
    ear::GainCalculatorDirectSpeakers calculator(layout);
    ear::DirectSpeakersTypeMetadata metadata;
    metadata.position = ear::PolarSpeakerPosition{0, 0, 0};
    std::vector<double> gains(layout.channels().size());
    expect_error<ear::adm_error>(calculator, metadata, gains,
                                 "origin has no point-source direction");
    metadata.speakerLabels = {"M+030"};
    calculator.calculate(metadata, gains, ignore_warnings);
    close(gains, {1, 0}, "an explicit label can route an origin-position speaker");

    metadata.speakerLabels.clear();
    const double center_gain = std::sqrt(0.5);
    for (double distance : {1.0, 1e-220}) {
        metadata.position = ear::PolarSpeakerPosition{0, 0, distance};
        calculator.calculate(metadata, gains, ignore_warnings);
        close(gains, {center_gain, center_gain}, "direction is independent of source distance");
    }
}

void point_source_fallback_requires_layout_coverage() {
    auto layout = ear::getLayout("0+5+0");
    // Keep the prior topology and move the actual rear speakers to the front
    // hemisphere, leaving the rear direction outside all real panning regions.
    for (auto& channel : layout.channels()) {
        if (channel.name() == "M+110") channel.polarPosition({60, 0, 1});
        if (channel.name() == "M-110") channel.polarPosition({-60, 0, 1});
    }
    ear::GainCalculatorDirectSpeakers calculator(layout);
    ear::DirectSpeakersTypeMetadata metadata;
    metadata.position = ear::PolarSpeakerPosition{180, 0, 1};
    std::vector<double> gains(layout.channels().size());
    expect_error<ear::invalid_argument>(calculator, metadata, gains,
                                        "rear direction is not covered by the point-source panner");
    metadata.speakerLabels = {"M+110"};
    calculator.calculate(metadata, gains, ignore_warnings);
    close(gains, {0, 0, 0, 0, 1, 0}, "explicit label routes after failed panning");
}
} // namespace

int main() {
    try {
        closest_polar_bound_uses_nominal_position();
        urn_lfe_uses_lfe_routing_without_frequency();
        point_source_fallback_requires_direction();
        point_source_fallback_requires_layout_coverage();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

// SPDX-License-Identifier: Apache-2.0
#include "external_hrtf.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <numbers>
#include <optional>

namespace ooa {
namespace {

constexpr std::uint32_t fit_rate = 48000, min_length = 16, max_length = 2048;
constexpr std::size_t min_measurements = 16, max_measurements = 16384;
constexpr double magnitude_from_hz = 2000, density_radius_degrees = 10;
constexpr std::size_t components = detail::sh_components;

using Complex = std::complex<double>;

void fft(std::vector<Complex>& data, bool inverse) {
    const auto n = data.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(data[i], data[j]);
    }
    for (std::size_t length = 2; length <= n; length <<= 1) {
        const double angle = (inverse ? 2 : -2) * std::numbers::pi / static_cast<double>(length);
        for (std::size_t start = 0; start < n; start += length)
            for (std::size_t j = 0; j < length / 2; ++j) {
                const Complex w = std::polar(1.0, angle * static_cast<double>(j));
                const auto odd = w * data[start + j + length / 2];
                data[start + j + length / 2] = data[start + j] - odd;
                data[start + j] += odd;
            }
    }
}

// The inverse of a symmetric positive definite 16 x 16 matrix, or nothing
// when a pivot is below `floor` relative to the largest diagonal entry.
std::optional<std::vector<double>> invert(std::vector<double> a, double floor) {
    std::vector<double> inverse(components * components);
    double scale = 0;
    for (std::size_t i = 0; i < components; ++i) {
        inverse[i * components + i] = 1;
        scale = std::max(scale, a[i * components + i]);
    }
    for (std::size_t c = 0; c < components; ++c) {
        std::size_t pivot = c;
        for (std::size_t r = c + 1; r < components; ++r)
            if (std::abs(a[r * components + c]) > std::abs(a[pivot * components + c])) pivot = r;
        if (!(std::abs(a[pivot * components + c]) > floor * scale)) return std::nullopt;
        for (std::size_t k = 0; k < components; ++k) {
            std::swap(a[c * components + k], a[pivot * components + k]);
            std::swap(inverse[c * components + k], inverse[pivot * components + k]);
        }
        const double s = 1 / a[c * components + c];
        for (std::size_t k = 0; k < components; ++k) {
            a[c * components + k] *= s;
            inverse[c * components + k] *= s;
        }
        for (std::size_t r = 0; r < components; ++r) {
            if (r == c) continue;
            const double f = a[r * components + c];
            if (f == 0) continue;
            for (std::size_t k = 0; k < components; ++k) {
                a[r * components + k] -= f * a[c * components + k];
                inverse[r * components + k] -= f * inverse[c * components + k];
            }
        }
    }
    return inverse;
}

std::string describe(const HrtfProvenance& p, std::size_t measurements) {
    std::string text = "SOFA " + (p.conventions.empty() ? std::string("HRIR") : p.conventions);
    for (const auto* part : {&p.title, &p.database, &p.listener})
        if (!part->empty()) text += ", " + *part;
    return text + ", " + std::to_string(measurements) + " directions, order-3 MagLS fit";
}

} // namespace

ExternalBinauralFilters::ExternalBinauralFilters(std::string name, detail::ShFilterBank bank,
                                                 HrtfProvenance provenance, std::uint32_t onset, double gain,
                                                 std::uint32_t measurements)
    : name_(std::move(name)), description_(describe(provenance, measurements)),
      source_(provenance.organization.empty() ? provenance.database : provenance.organization),
      bank_(std::move(bank)), provenance_(std::move(provenance)), onset_(onset), measurements_(measurements),
      gain_(gain), set_{name_, description_, source_, provenance_.sha256, fit_rate, bank_.length,
                        detail::sh_order, no_iamf_profile} {}

ExternalFiltersResult fit_external_filters(std::string name, std::uint32_t sample_rate, std::uint32_t length,
                                           std::span<const HrtfMeasurement> measurements,
                                           HrtfProvenance provenance) {
    if (name.empty() || name.size() > 64) return {HrtfError::invalid_name, {}};
    if (sample_rate != fit_rate) return {HrtfError::unsupported_sample_rate, {}};
    if (length < min_length || length > max_length) return {HrtfError::unsupported_length, {}};
    if (measurements.size() < min_measurements) return {HrtfError::too_few_measurements, {}};
    if (measurements.size() > max_measurements) return {HrtfError::too_many_measurements, {}};
    const std::size_t count = measurements.size();

    // The common onset, and the checks it needs.
    std::uint32_t onset = length;
    for (const auto& m : measurements) {
        if (!std::isfinite(m.azimuth) || !std::isfinite(m.elevation) || std::abs(m.elevation) > 90 ||
            m.left.size() != length || m.right.size() != length)
            return {HrtfError::invalid_values, {}};
        for (const auto ear : {m.left, m.right}) {
            float peak = 0;
            for (const float x : ear) {
                if (!std::isfinite(x)) return {HrtfError::invalid_values, {}};
                peak = std::max(peak, std::abs(x));
            }
            if (!(peak > 0)) return {HrtfError::invalid_values, {}};
            const auto first = std::find_if(ear.begin(), ear.end(), [&](float x) { return std::abs(x) >= 0.1f * peak; });
            onset = std::min(onset, static_cast<std::uint32_t>(first - ear.begin()));
        }
    }

    // Density weights and the weighted normal matrix.
    std::vector<std::array<double, 3>> points(count);
    std::vector<std::array<double, components>> harmonics(count);
    for (std::size_t j = 0; j < count; ++j) {
        const double a = measurements[j].azimuth * std::numbers::pi / 180;
        const double e = measurements[j].elevation * std::numbers::pi / 180;
        points[j] = {std::cos(e) * std::cos(a), std::cos(e) * std::sin(a), std::sin(e)};
        harmonics[j] = detail::sh_sn3d(measurements[j].azimuth, measurements[j].elevation);
    }
    const double near = std::cos(density_radius_degrees * std::numbers::pi / 180);
    std::vector<double> weights(count);
    double total = 0;
    for (std::size_t j = 0; j < count; ++j) {
        std::size_t neighbours = 0;
        for (std::size_t i = 0; i < count; ++i)
            neighbours += points[i][0] * points[j][0] + points[i][1] * points[j][1] + points[i][2] * points[j][2] > near;
        weights[j] = 1.0 / static_cast<double>(neighbours);
        total += weights[j];
    }
    std::vector<double> normal(components * components);
    for (std::size_t j = 0; j < count; ++j) {
        weights[j] /= total;
        for (std::size_t a = 0; a < components; ++a)
            for (std::size_t b = 0; b < components; ++b)
                normal[a * components + b] += weights[j] * harmonics[j][a] * harmonics[j][b];
    }
    const auto inverse = invert(normal, 1e-6);
    if (!inverse) return {HrtfError::insufficient_coverage, {}};

    const std::size_t size = std::bit_ceil(std::size_t{2} * length), bins = size / 2 + 1;
    detail::ShFilterBank bank{length, std::vector<float>(components * length), std::vector<float>(components * length)};
    std::vector<Complex> buffer(size);
    std::vector<std::complex<float>> spectra(count * bins);
    std::vector<Complex> fitted(components * bins);
    std::array<double, 2> energy{};
    for (std::size_t ear = 0; ear < 2; ++ear) {
        for (std::size_t j = 0; j < count; ++j) {
            const auto response = ear ? measurements[j].right : measurements[j].left;
            std::fill(buffer.begin(), buffer.end(), Complex{});
            // Advanced by the onset, circularly within the period.
            for (std::uint32_t t = 0; t < length; ++t) buffer[(t + size - onset) % size] = response[t];
            fft(buffer, false);
            for (std::size_t b = 0; b < bins; ++b) spectra[j * bins + b] = std::complex<float>(buffer[b]);
        }
        const auto first_magnitude = static_cast<std::size_t>(
            std::ceil(magnitude_from_hz * static_cast<double>(size) / fit_rate));
        for (std::size_t b = 0; b < bins; ++b) {
            std::array<Complex, components> right_side{};
            for (std::size_t j = 0; j < count; ++j) {
                Complex target(spectra[j * bins + b]);
                if (b >= first_magnitude && b > 0) {
                    Complex previous{};
                    for (std::size_t k = 0; k < components; ++k) previous += harmonics[j][k] * fitted[k * bins + b - 1];
                    target = std::polar(std::abs(target), std::arg(previous));
                }
                for (std::size_t k = 0; k < components; ++k) right_side[k] += weights[j] * harmonics[j][k] * target;
            }
            for (std::size_t k = 0; k < components; ++k) {
                Complex sum{};
                for (std::size_t i = 0; i < components; ++i) sum += (*inverse)[k * components + i] * right_side[i];
                fitted[k * bins + b] = sum;
            }
        }
        auto& out = ear ? bank.right : bank.left;
        for (std::size_t k = 0; k < components; ++k) {
            std::fill(buffer.begin(), buffer.end(), Complex{});
            for (std::size_t b = 0; b < bins; ++b) {
                // Real signals: a real DC and Nyquist bin.
                const bool edge = b == 0 || b == bins - 1;
                buffer[b] = edge ? Complex(fitted[k * bins + b].real()) : fitted[k * bins + b];
                if (!edge) buffer[size - b] = std::conj(fitted[k * bins + b]);
            }
            fft(buffer, true);
            // Delay by the onset again; what the fit put before time zero
            // wraps to the end of the period and falls outside the length.
            const auto order = static_cast<std::size_t>(std::sqrt(static_cast<double>(k)));
            for (std::uint32_t t = 0; t < length; ++t) {
                const double x = buffer[(t + size - onset) % size].real() / static_cast<double>(size);
                out[k * length + t] = static_cast<float>(x);
                energy[ear] += x * x / static_cast<double>(2 * order + 1);
            }
        }
    }
    const double diffuse = (energy[0] + energy[1]) / 2;
    if (!(diffuse > 0) || !std::isfinite(diffuse)) return {HrtfError::invalid_values, {}};
    const double gain = 1 / std::sqrt(diffuse);
    for (auto* ear : {&bank.left, &bank.right})
        for (auto& x : *ear) x = static_cast<float>(x * gain);
    return {HrtfError::none,
            std::make_shared<const ExternalBinauralFilters>(std::move(name), std::move(bank), std::move(provenance),
                                                            onset, gain, static_cast<std::uint32_t>(count))};
}

} // namespace ooa

// SPDX-License-Identifier: Apache-2.0
// Rate conversion for ExSS mix voices, checked against an independent direct
// convolution and against analytic tones, sweeps and impulses.
#include "../src/dts/mix_resampler.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using ooa::dts::MixResampler;
using Signal = std::vector<float>;

struct Clock {
    unsigned low, high;
    int half;
    long double beta;
};

void check(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

// Independent long double Kaiser prototype with the midpoint of the transition as cutoff.
std::vector<long double> reference_taps(Clock clock) {
    const auto [low, high, half, beta] = clock;
    const auto i0 = [](long double x) {
        long double sum = 1, term = 1;
        for (int k = 1; k < 200; ++k) {
            term *= (x / (2 * k)) * (x / (2 * k));
            sum += term;
        }
        return sum;
    };
    std::vector<long double> h(2 * half + 1);
    const long double fc = (20000 + low / 2) / (2.0L * high);
    long double sum = 0;
    for (int k = -half; k <= half; ++k) {
        const long double x = 2 * fc * k, r = k / static_cast<long double>(half);
        const long double sinc = k ? std::sin(std::numbers::pi_v<long double> * x) /
                                         (std::numbers::pi_v<long double> * x) : 1.0L;
        sum += h[k + half] = 2 * fc * sinc * i0(beta * std::sqrt(1 - r * r)) / i0(beta);
    }
    for (auto& v : h) v /= sum;
    return h;
}

// Zero-stuffed interpolation or decimation of the whole signal, written as
// the textbook convolution with input sample k at output 2k (or 2m at m).
Signal direct(Clock clock, const Signal& input, unsigned channels, bool up) {
    const int half = clock.half;
    const auto h = reference_taps(clock);
    const auto frames = static_cast<long>(input.size() / channels);
    const auto out_frames = up ? 2 * frames : frames / 2;
    // Interpolation normalises each output phase to unit DC gain.
    long double gain[2]{};
    for (int j = -half; j <= half; ++j) gain[(j % 2 + 2) % 2] += h[j + half];
    Signal output(static_cast<std::size_t>(out_frames) * channels);
    for (long n = 0; n < out_frames; ++n)
        for (unsigned c = 0; c < channels; ++c) {
            long double acc = 0;
            for (int j = -half; j <= half; ++j) {
                const long t = up ? n - j : 2 * n - j; // Position on the higher clock.
                if (up && t % 2) continue;
                const long k = up ? t / 2 : t;
                if (k < 0 || k >= frames) continue;
                acc += input[k * channels + c] * h[j + half] / (up ? gain[n % 2] : 1.0L);
            }
            output[n * channels + c] = static_cast<float>(acc);
        }
    return output;
}

// Feed the input in the given chunk pattern and read whenever possible.
Signal stream(Clock clock, const Signal& input, unsigned channels, bool up, const std::vector<unsigned>& chunks,
              std::function<void(MixResampler&)> midway = {}) {
    MixResampler r(up ? clock.low : clock.high, up ? clock.high : clock.low, channels);
    Signal output;
    const auto frames = input.size() / channels;
    std::size_t at = 0;
    for (std::size_t i = 0; at < frames; ++i) {
        const auto n = std::min<std::size_t>(chunks[i % chunks.size()], frames - at);
        r.push(std::span(input).subspan(at * channels, n * channels));
        at += n;
        const auto part = r.read(static_cast<unsigned>(r.available()));
        output.insert(output.end(), part.begin(), part.end());
        if (i == 3 && midway) midway(r);
    }
    r.end();
    const auto tail = r.read(static_cast<unsigned>(r.available()));
    output.insert(output.end(), tail.begin(), tail.end());
    check(r.available() == 0, "resampler drained");
    return output;
}

Signal tones(unsigned rate, std::size_t frames, const std::vector<double>& freqs, double amplitude = 0.5) {
    const auto channels = freqs.size();
    Signal s(frames * channels);
    for (std::size_t i = 0; i < frames; ++i)
        for (std::size_t c = 0; c < channels; ++c)
            s[i * channels + c] = static_cast<float>(amplitude * std::sin(2 * std::numbers::pi * freqs[c] * i / rate + 0.3 * c));
    return s;
}

double peak_error(const Signal& a, const Signal& b, std::size_t channels, std::size_t skip) {
    double worst = 0;
    const auto frames = std::min(a.size(), b.size()) / channels;
    for (std::size_t i = skip; i + skip < frames; ++i)
        for (std::size_t c = 0; c < channels; ++c)
            worst = std::max(worst, std::abs(static_cast<double>(a[i * channels + c]) - b[i * channels + c]));
    return worst;
}

void prototype_matches_reference(Clock clock) {
    const MixResampler down(clock.high, clock.low, 1);
    const auto& taps = down.prototype();
    const auto ref = reference_taps(clock);
    check(taps.size() == ref.size(), "tap count");
    for (std::size_t i = 0; i < taps.size(); ++i) {
        check(std::abs(taps[i] - static_cast<double>(ref[i])) < 1e-15, "prototype tap " + std::to_string(i));
        check(taps[i] == taps[taps.size() - 1 - i], "symmetric prototype");
    }
}

// Measure the symmetric FIR on a 1 Hz grid, including both band edges.
// The interpolator's signal and image each see half its phase-normalised
// filter response because inserting zeros halves the input amplitude.
void frequency_response(Clock clock) {
    const MixResampler down(clock.high, clock.low, 1);
    const auto& h = down.prototype();
    const int half = clock.half;
    double dc[2]{}, ripple = 0, stop = 0;
    for (int j = 0; j <= 2 * half; ++j) dc[j % 2] += h[j];
    for (unsigned hz = 0; hz <= clock.high / 2; ++hz) {
        const double omega = 2 * std::numbers::pi * hz / clock.high;
        double phase[2]{h[half], 0};
        for (int j = 1; j <= half; ++j)
            phase[j % 2] += 2 * h[half + j] * std::cos(omega * j);
        for (double gain : {phase[0] + phase[1], (phase[0] / dc[0] + phase[1] / dc[1]) / 2}) {
            if (hz <= 20000) ripple = std::max(ripple, std::abs(20 * std::log10(gain)));
            if (hz >= clock.low / 2) stop = std::max(stop, std::abs(gain));
        }
    }
    std::printf("%u/%u Hz: pass ripple %.8f dB, stop peak %.3f dB\n",
                clock.low, clock.high, ripple, 20 * std::log10(stop));
    check(ripple <= 0.0001 && stop <= 1e-5, "pass band ripple and stop band rejection");
}

// Streaming in AU-sized and odd chunks equals the whole-signal convolution.
void matches_direct_convolution(Clock clock) {
    for (const bool up : {true, false}) {
        const unsigned rate = up ? clock.low : clock.high;
        auto input = tones(rate, 3000, {997.0, 15011.0, up ? clock.low / 2.0 - 1000 : 31000.0});
        input[1500 * 3 + 1] = 0.9f; // An impulse on one channel only.
        const auto expected = direct(clock, input, 3, up);
        for (const auto& chunks : {std::vector<unsigned>{512}, {1024}, {1, 37, 700, 41}, {3000}}) {
            const auto actual = stream(clock, input, 3, up, chunks);
            check(actual.size() == expected.size(), "output length");
            check(peak_error(actual, expected, 3, 0) <= 2e-7, "direct convolution");
        }
    }
}

// Sample k and double-rate sample 2k share an instant: an impulse stays
// centred and its response is exactly symmetric.
void alignment(Clock clock) {
    const int half = clock.half;
    Signal low(2048), high(4096);
    low[1000] = 1.0f;
    auto up = stream(clock, low, 1, true, {512});
    check(std::ranges::max_element(up) - up.begin() == 2000, "interpolation impulse centre");
    for (int j = 1; j <= half; ++j) check(up[2000 + j] == up[2000 - j], "interpolation symmetry");
    check(up[2000 + half + 1] == 0 && up[2000 - half - 1] == 0, "interpolation support");
    high[2000] = 1.0f;
    auto down = stream(clock, high, 1, false, {1024});
    check(std::ranges::max_element(down) - down.begin() == 1000, "decimation impulse centre");
    for (int j = 1; j <= half / 2; ++j) check(down[1000 + j] == down[1000 - j], "decimation symmetry");
    // An odd input sample lies halfway between two output instants.
    high[2000] = 0.0f;
    high[2001] = 1.0f;
    down = stream(clock, high, 1, false, {1024});
    check(down[1000] == down[1001] && down[1000] > down[999] && down[1001] > down[1002],
          "decimation half-sample position");
}

// Pass band to 20 kHz within 1e-5 of the analytic tone at amplitude 0.5.
void pass_band(Clock clock) {
    const std::vector<double> freqs{1000.0, 10000.0, 19500.0, 20000.0};
    for (const bool up : {true, false}) {
        const unsigned in_rate = up ? clock.low : clock.high, out_rate = up ? clock.high : clock.low;
        const auto input = tones(in_rate, up ? 6000 : 12000, freqs);
        const auto actual = stream(clock, input, freqs.size(), up, {up ? 512u : 1024u});
        const auto expected = tones(out_rate, actual.size() / freqs.size(), freqs);
        const auto error = peak_error(actual, expected, freqs.size(), 2 * clock.half);
        std::printf("pass band %u->%u: peak error %.3g\n", in_rate, out_rate, error);
        check(error <= 1e-5, "pass band error");
    }
}

// Decimation rejects aliases from the lower Nyquist frequency onwards.
void aliasing(Clock clock) {
    const std::vector<double> freqs{clock.low / 2.0 + 500, 30000.0, 40000.0, clock.low - 1000.0, clock.low / 2.0};
    const auto actual = stream(clock, tones(clock.high, 12000, freqs), freqs.size(), false, {1024});
    const auto error = peak_error(actual, Signal(actual.size()), freqs.size(), 2 * clock.half);
    std::printf("alias peak %.3g (%.1f dB below 0.5)\n", error, 20 * std::log10(0.5 / error));
    check(error <= 5e-6, "alias rejection");
}

Signal sweep(unsigned rate, std::size_t frames, double f0, double f1, double seconds) {
    Signal s(frames);
    const double k = (f1 - f0) / seconds;
    for (std::size_t i = 0; i < frames; ++i) {
        const double t = static_cast<double>(i) / rate;
        s[i] = static_cast<float>(0.5 * std::sin(2 * std::numbers::pi * (f0 * t + k * t * t / 2)));
    }
    return s;
}

// Linear sweeps: the pass band follows the analytic sweep, the stop band of
// the decimator stays below 1e-5, and the transition is skipped.
void sweeps(Clock clock) {
    const auto half = clock.half;
    const double high_end = clock.high / 2.0 - 20, low_end = clock.low / 2.0 - 20;
    const auto high = sweep(clock.high, clock.high, 20.0, high_end, 1.0);
    const auto down = stream(clock, high, 1, false, {1024});
    const auto reference = sweep(clock.low, clock.low, 20.0, high_end, 1.0);
    double pass = 0, stop = 0;
    for (std::size_t i = 2 * half; i + 2 * half < down.size(); ++i) {
        const double f = 20.0 + (high_end - 20.0) * i / clock.low;
        if (f <= 19500) pass = std::max(pass, std::abs(static_cast<double>(down[i]) - reference[i]));
        if (f >= clock.low / 2 + 500) stop = std::max(stop, std::abs(static_cast<double>(down[i])));
    }
    const auto low = sweep(clock.low, clock.low, 20.0, low_end, 1.0);
    const auto up = stream(clock, low, 1, true, {512});
    const auto target = sweep(clock.high, clock.high, 20.0, low_end, 1.0);
    double image = 0;
    for (std::size_t i = 4 * half; i + 4 * half < up.size(); ++i) {
        const double f = 20.0 + (low_end - 20.0) * i / clock.high;
        if (f <= 19500) image = std::max(image, std::abs(static_cast<double>(up[i]) - target[i]));
    }
    std::printf("sweep: %u->%u pass %.3g stop %.3g, %u->%u pass %.3g\n",
                clock.high, clock.low, pass, stop, clock.low, clock.high, image);
    check(pass <= 2e-5 && stop <= 1e-5 && image <= 2e-5, "sweep");
}

// Channels stay separate; an inverted copy is inverted exactly.
void channels(Clock clock) {
    for (const bool up : {true, false}) {
        auto input = tones(up ? clock.low : clock.high, 4000, {5000.0, 5000.0, 0.0});
        for (std::size_t i = 0; i < 4000; ++i) {
            input[i * 3 + 1] = -input[i * 3];
            input[i * 3 + 2] = 0.0f;
        }
        const auto output = stream(clock, input, 3, up, {up ? 512u : 1024u});
        for (std::size_t i = 0; i < output.size() / 3; ++i) {
            check(output[i * 3 + 1] == -output[i * 3], "inverted channel");
            check(output[i * 3 + 2] == 0.0f, "silent channel");
        }
    }
}

// A copy taken mid-stream continues exactly like the original (snapshot and
// preroll), and the output length is the exact rate multiple.
void copies_and_length(Clock clock) {
    for (const bool up : {true, false}) {
        const auto input = tones(up ? clock.low : clock.high, 5120, {440.0, 12345.0});
        const auto whole = stream(clock, input, 2, up, {up ? 512u : 1024u});
        check(whole.size() == (up ? input.size() * 2 : input.size() / 2), "exact length");
        Signal resumed;
        std::size_t produced = 0;
        stream(clock, input, 2, up, {up ? 512u : 1024u}, [&](MixResampler& r) {
            MixResampler copy = r;
            produced = copy.produced();
            const auto pushed = copy.pushed();
            copy.push(std::span(input).subspan(pushed * 2));
            copy.end();
            resumed = copy.read(static_cast<unsigned>(copy.available()));
        });
        check(Signal(whole.begin() + produced * 2, whole.end()) == resumed, "copy continues identically");
    }
}

void lookahead_is_enforced(Clock clock) {
    MixResampler up(clock.low, clock.high, 1), down(clock.high, clock.low, 1);
    const auto half = static_cast<unsigned>(clock.half);
    check(up.lookahead() == half / 2 && down.lookahead() == half, "input lookahead");
    check(up.output_lookahead() == half && down.output_lookahead() == half / 2, "output lookahead");
    up.push(Signal(512));
    down.push(Signal(1024));
    check(up.available() == 2 * (512 - half / 2) && down.available() == (1024 - half + 1) / 2, "available output");
    bool refused = false;
    try {
        (void)up.read(2 * 512);
    } catch (std::string_view) {
        refused = true;
    }
    check(refused, "read past the lookahead");
    // Constant input stays constant at either rate.
    MixResampler flat(clock.low, clock.high, 1);
    flat.push(Signal(1024, 0.25f));
    const auto out = flat.read(1024);
    for (std::size_t i = 2 * half; i < out.size(); ++i) check(std::abs(out[i] - 0.25f) <= 1e-7f, "DC gain");
}
} // namespace

int main() {
    for (Clock clock : {Clock{48000, 96000, 80, 10.06L}, Clock{44100, 88200, 144, 10.5L}}) {
        prototype_matches_reference(clock);
        frequency_response(clock);
        matches_direct_convolution(clock);
        alignment(clock);
        pass_band(clock);
        aliasing(clock);
        sweeps(clock);
        channels(clock);
        copies_and_length(clock);
        lookahead_is_enforced(clock);
    }
    for (const auto& [in, out] : {std::pair{48000u, 48000u}, {44100u, 96000u}, {48000u, 88200u},
                                  {32000u, 64000u}, {48000u, 192000u}, {44100u, 176400u}}) {
        check(!MixResampler::supported(in, out), "unsupported ratio");
    }
}

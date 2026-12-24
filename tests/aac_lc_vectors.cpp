// SPDX-License-Identifier: Apache-2.0
#include "aac/channels.hpp"
#include "aac/filterbank.hpp"
#include "fixtures/aac_lc.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <numbers>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string>

namespace {
using namespace aac_fixture;
using ooa::aac::Decoder;
using std::numbers::pi;
constexpr unsigned frame = 1024;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

void near(double actual, double expected, unsigned index) {
    if (std::abs(actual - expected) <= 1e-7) return;
    std::fprintf(stderr, "At %u got %.10g, expected %.10g\n", index, actual, expected);
    throw std::runtime_error("AAC-LC PCM mismatch");
}

// Decode both halves of an isolated transform, followed by one more silent
// unit to check that the overlap lasts exactly one frame.
using Plane = std::array<float, 2 * frame>;
template<unsigned channels>
auto isolated(const Bytes& packet) {
    ooa::aac::Filterbank bank;
    Decoder decoder(bank, 3, channels);
    const auto quiet = channels == 1 ? mono(0) : stereo(0, 0);
    std::array<Plane, channels> planes;
    std::array<float, channels * frame> pcm;
    for (unsigned u = 0; u < 3; ++u) {
        pcm.fill(std::numeric_limits<float>::quiet_NaN());
        CHECK(decoder.decode(u == 0 ? packet : quiet, pcm));
        if (u == 2) {
            CHECK(std::all_of(pcm.begin(), pcm.end(), [](float x) { return x == 0; }));
        } else {
            for (unsigned c = 0; c < channels; ++c)
                std::copy_n(pcm.data() + c * frame, frame, planes[c].data() + u * frame);
        }
    }
    return planes;
}

// One escaped pair (+17, -35), a pulse on the second line and a first-order
// TNS filter over the transmitted band. Both signs precede both escapes.
Bytes pulse_and_tns() {
    Bits b;
    b.put(7, 0);
    b.put(8, 164);
    ics_info(b, 0, false);
    b.put(4, 11); b.put(5, 1); b.put(1, 0);
    b.put(1, 1); b.put(2, 0); b.put(6, 0); b.put(5, 1); b.put(4, 2); // pulse
    b.put(1, 1); b.put(2, 1); b.put(1, 0); b.put(6, 49); b.put(5, 1); // TNS
    b.put(1, 0); b.put(1, 1); b.put(2, 1); // forward, compressed +1
    b.put(1, 0); // gain_control_data_present
    b.put(5, 4); b.put(2, 1); // (16,16), signs +/-
    b.put(5, 1); b.put(7, 0x43); // 16+1, 32+3
    b.put(4, 0); // (0,0)
    b.put(3, 7);
    return b.bytes;
}

void spectral_tools() {
    const auto [pcm] = isolated<1>(pulse_and_tns());
    const double r = -std::sin(pi / 7);
    const double a = std::pow(17., 4. / 3.) / 512;
    const double b = -std::pow(37., 4. / 3.) / 512 + r * a;
    for (unsigned n = 0; n < pcm.size(); ++n)
        near(pcm[n], sine(n) * (a * basis(n, 0) + b * (basis(n, 1) + r * basis(n, 2)
                                                       + r * r * basis(n, 3))), n);
}

void stereo_tools() {
    auto check = [](const Bytes& au, double left0, double left1, double right0, double right1) {
        const auto [left, right] = isolated<2>(au);
        for (unsigned n = 0; n < left.size(); ++n) {
            const double a = sine(n) * basis(n, 0), b = sine(n) * basis(n, 1);
            near(left[n], left0 * a + left1 * b, n);
            near(right[n], right0 * a + right1 * b, n);
        }
    };
    check(stereo(1, 1, 0, false, false), .25, 0, 0, -.125); // independent windows
    check(stereo(1, 1, 1, false), .25, 0, 0, -.125);
    for (unsigned ms : {1u, 2u})
        check(stereo(1, 1, ms), .25, -.125, .25, .125);
    // Only an explicitly signalled ms_used bit reverses intensity polarity.
    for (unsigned book : {14u, 15u}) {
        const double level = book == 15 ? .125 : -.125;
        check(stereo(1, book), .25, 0, level, 0);
        check(stereo(1, book, 1), .25, 0, -level, 0);
        check(stereo(1, book, 2), .25, 0, level, 0);
    }
}

// A forward MDCT recovers the original normalized lines from overlapping PCM.
double project(std::span<const float> pcm, unsigned k) {
    const auto length = static_cast<unsigned>(pcm.size() / 2);
    double sum = 0;
    for (unsigned n = 0; n < pcm.size(); ++n)
        sum += pcm[n] * sine(n, length) * basis(n, k, length);
    return 2 * sum / length;
}

// Project the decoded PNS waveform onto the four transmitted lines. Check
// energy and stereo correlation independently of the chosen random sequence.
void pns() {
    auto analyse = [](const Plane& pcm, double level) {
        std::array<double, 4> lines{};
        for (unsigned k = 0; k < lines.size(); ++k) lines[k] = project(pcm, k);
        near(std::inner_product(lines.begin(), lines.end(), lines.begin(), 0.), level * level, 0);
        return lines;
    };
    for (unsigned ms : {0u, 1u, 2u}) {
        const auto [left, right] = isolated<2>(stereo(13, 13, ms));
        const auto l = analyse(left, .25), r = analyse(right, .125);
        const auto dot = std::inner_product(l.begin(), l.end(), r.begin(), 0.);
        if (ms) near(dot, .25 * .125, ms);
        else CHECK(std::abs(dot) < .25 * .125 - 1e-7);
    }
}

void switching() {
    ooa::aac::Filterbank bank;
    Decoder decoder(bank, 4, 1); // 44.1 kHz
    std::array<float, 5 * frame> pcm;
    unsigned at = 0;
    for (const auto& au : {mono(1, 0, true), mono(1, 1), mono(1, 2), mono(1, 3), mono(0)}) {
        CHECK(decoder.decode(au, std::span(pcm).subspan(at, frame)));
        at += frame;
    }
    // The first transform starts on a sine slope. Two adjacent k=0 lines
    // at equal gain form a rotation at mirrored indices in the KBD overlap.
    for (unsigned n = 0; n < frame; ++n) {
        near(pcm[n], .25 * sine(n) * basis(n, 0), n);
        const double a = pcm[frame + n], b = pcm[2 * frame - 1 - n];
        near(a * a + b * b, .25 * .25, frame + n);
        near(pcm[4 * frame + n], .25 * sine(frame + n) * basis(frame + n, 0), 4 * frame + n);
    }
    // KBD(alpha=4)[256] from integrating I0 on the 1025-point Kaiser grid.
    // This anchor distinguishes the inherited slope from a sine overlap.
    constexpr double rise = .17882238442979956;
    near(pcm[frame + 256], .25 * (rise * basis(256, 0) +
         std::sqrt(1 - rise * rise) * basis(frame + 256, 0)), frame + 256);

    // LONG_START and LONG_STOP leave flat sections around eight overlapping
    // short transforms. The grouped lines alternate between bins 0 and 1.
    for (unsigned n = 0; n < 448; ++n) {
        near(pcm[2 * frame + n], .25 * basis(frame + n, 0), 2 * frame + n);
        near(pcm[3 * frame + 576 + n], .25 * basis(576 + n, 0), 3 * frame + 576 + n);
    }
    for (unsigned w = 0; w < 8; ++w) {
        const auto window = std::span(pcm).subspan(2 * frame + 448 + 128 * w, 256);
        near(project(window, 0), w % 2 ? 0 : .25, w);
        near(project(window, 1), w % 2 ? -.25 : 0, w);
    }
}

// An unaligned FIL, one SCE, a byte-aligned DSE and a final EXT_FILL.
// The ancillary bytes include ID_END patterns, which must remain opaque.
Bytes with_ancillary(std::initializer_list<unsigned> extensions) {
    Bits b;
    b.put(3, 6); b.put(4, static_cast<unsigned>(extensions.size()));
    for (auto byte : extensions) b.put(8, byte);
    b.put(7, 0);
    channel(b, 1, 0, false, false, false);
    b.put(3, 4); b.put(4, 0); b.put(1, 1); b.put(8, 2);
    while (b.used % 8) b.put(1, 0);
    b.put(16, 0xffe5);
    b.put(3, 6); b.put(4, 1); b.put(8, 0);
    b.put(3, 7);
    return b.bytes;
}

void ancillary() {
    // DRC, data element, fill data. The original level is preserved.
    const auto good = with_ancillary({0xb0, 0x18, 0x20, 0x01, 0xff, 0x10, 0xa5});
    CHECK(isolated<1>(good) == isolated<1>(mono()));
    ooa::aac::Filterbank bank;
    Decoder decoder(bank, 3, 1);
    std::array<float, frame> pcm;
    CHECK(!decoder.decode(with_ancillary({0xb0}), pcm)); // truncated DRC
    CHECK(!decoder.decode(with_ancillary({0xb0, 0x18, 0xd0}), pcm)); // SBR after DRC
}

void program_config() {
    // A leading PCE with an associated DSE and a comment containing ID_END.
    auto prefix = [](bool pair, unsigned object = 1, unsigned rate = 3, unsigned comment = 2) {
        Bits b;
        b.put(3, 5); b.put(4, 0); b.put(2, object); b.put(4, rate);
        b.put(4, 1); b.put(4, 0); b.put(4, 0); // one front element
        b.put(2, 0); b.put(3, 1); b.put(4, 0); // one associated data element
        b.put(3, 0); // no mixdowns
        b.put(1, pair); b.put(4, 0); b.put(4, 3); // audio tag 0, DSE tag 3
        while (b.used % 8) b.put(1, 0);
        b.put(8, comment); b.put(16, 0xffe0);
        b.put(3, 4); b.put(4, 3); b.put(1, 0); b.put(8, 1); b.put(8, 0x7f);
        return b.bytes;
    };
    auto with = [](Bytes header, const Bytes& payload) {
        header.insert(header.end(), payload.begin(), payload.end());
        return header;
    };
    const auto single = with(prefix(false), mono());
    const auto pair = with(prefix(true), stereo());
    CHECK(isolated<1>(single) == isolated<1>(mono()));
    CHECK(isolated<2>(pair) == isolated<2>(stereo()));

    ooa::aac::Filterbank bank;
    Decoder decoder(bank, 3, 2);
    std::array<float, 2 * frame> pcm;
    CHECK(!decoder.decode(single, pcm)); // in-band PCE cannot switch a coupled substream to mono
    CHECK(!decoder.decode(with(prefix(true, 0), stereo()), pcm)); // AAC Main
    CHECK(!decoder.decode(with(prefix(true, 1, 4), stereo()), pcm)); // 44.1 kHz
    CHECK(!decoder.decode(with({0x80, 0x00}, pair), pcm)); // DSE before PCE
    CHECK(!decoder.decode(with(prefix(true, 1, 3, 255), stereo()), pcm)); // comment exceeds AU
}

void rejected_units() {
    ooa::aac::Filterbank bank;
    Decoder single(bank, 3, 1);
    std::array<float, frame> mono_pcm;
    CHECK(!single.decode(stereo(), mono_pcm));

    const auto noise = stereo(13, 13);
    auto joined = noise;
    joined.insert(joined.end(), noise.begin(), noise.end());
    Decoder decoder(bank, 3, 2), clean(bank, 3, 2);
    std::array<float, 2 * frame> pcm, expected;
    auto accepted = [&](const Bytes& packet) {
        CHECK(decoder.decode(packet, pcm));
        CHECK(clean.decode(packet, expected));
        CHECK(pcm == expected);
    };
    accepted(stereo());
    CHECK(!decoder.decode(noise, std::span(pcm).first(pcm.size() - 1)));
    for (unsigned size = 0; size < noise.size(); ++size)
        CHECK(!decoder.decode(std::span(noise).first(size), pcm));
    for (const auto& invalid : {joined, mono(), stereo(1, 13, 1), stereo(13, 1, 2),
                               stereo(15, 1), stereo(1, 15, 0, false, false), stereo(1, 1, 3)})
        CHECK(!decoder.decode(invalid, pcm));
    CHECK(pcm == expected); // no partial PCM writes on rejection
    accepted(noise); // compare both previous overlap and noise state
    accepted(stereo(0, 0));
}
} // namespace

int main() {
    spectral_tools();
    stereo_tools();
    pns();
    switching();
    ancillary();
    program_config();
    rejected_units();
}

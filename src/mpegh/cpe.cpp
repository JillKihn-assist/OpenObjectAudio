// SPDX-License-Identifier: Apache-2.0
#include "cpe.hpp"

#include <kiss_fft.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <numbers>
#include <type_traits>

// Read-only tables in the pinned FFmpeg 9.0.2 static libavcodec (aactab.c).
extern "C" {
extern const std::uint16_t* const ff_swb_offset_1024[];
extern const std::uint32_t ff_aac_scalefactor_code[121];
extern const std::uint8_t ff_aac_scalefactor_bits[121];
extern const std::uint32_t ff_aac_ac_hash_m[742];
extern const std::uint8_t ff_aac_ac_lookup_m[742];
extern const std::uint16_t ff_aac_ac_msb_cdfs[64][17];
extern const std::uint16_t ff_aac_ac_lsb_cdfs[3][4];
}

namespace ooa::mpegh {
namespace {
using namespace std::string_view_literals;
constexpr unsigned n = 1024;
constexpr unsigned max_bands = 49;
using Spectrum = std::array<double, n>;
static_assert(std::is_same_v<kiss_fft_scalar, double>);

unsigned read(BitReader& bits, unsigned width) {
    std::uint64_t value;
    if (!bits.read(width, value)) throw "truncated MPEG-H channel pair"sv;
    return static_cast<unsigned>(value);
}

int scale_delta(BitReader& bits) {
    // The complete prefix code has one fewer branch than leaves. Number
    // its branches first, followed by the leaves in symbol order.
    constexpr unsigned first_leaf = std::size(ff_aac_scalefactor_code) - 1;
    static const auto tree = [] {
        std::array<std::array<unsigned, 2>, first_leaf> nodes{};
        unsigned branches = 1;
        for (unsigned i = 0; i < std::size(ff_aac_scalefactor_code); ++i) {
            unsigned node = 0;
            for (unsigned k = ff_aac_scalefactor_bits[i]; k > 0; --k) {
                auto& link = nodes[node][(ff_aac_scalefactor_code[i] >> (k - 1)) & 1];
                if (k == 1) link = first_leaf + i;
                else if (!link) link = branches++;
                node = link;
            }
        }
        return nodes;
    }();
    unsigned node = 0;
    while (node < first_leaf) node = tree[node][read(bits, 1)];
    return static_cast<int>(node - first_leaf) - 60;
}

const auto& model(unsigned context) {
    // Packed keys carry the exact match in the low byte. The final
    // 0xffffff sentinel bounds every context, including escape levels.
    const auto keys = std::span(ff_aac_ac_hash_m);
    const auto entry = std::lower_bound(keys.begin(), keys.end(), context << 8);
    const auto row = (*entry >> 8) == context ? *entry & 255 : ff_aac_ac_lookup_m[entry - keys.begin()];
    return ff_aac_ac_msb_cdfs[row];
}

// ISO/IEC 23003-3 §7.4. The code register sees 14 bits beyond the
// consumed range. Only that preview may extend past the AU with zeros.
class Arithmetic {
    BitReader& payload_;
    BitReader preview_;
    unsigned low_{}, high_{65536}, code_{};

public:
    explicit Arithmetic(BitReader& bits) : payload_(bits), preview_(bits) {
        if (!payload_.skip(2)) throw "truncated MPEG-H arithmetic code"sv;
        const auto width = static_cast<unsigned>(std::min<std::size_t>(16, preview_.remaining_bits()));
        code_ = read(preview_, width) << (16 - width);
    }

    unsigned symbol(std::span<const std::uint16_t> cdf) {
        // The descending CDF ends in zero. Each interval is [low, high).
        const unsigned range = high_ - low_;
        unsigned value = 0;
        for (const auto probability : cdf) {
            const unsigned split = low_ + ((probability * range) >> 14);
            if (code_ >= split) {
                low_ = split;
                break;
            }
            high_ = split;
            ++value;
        }
        while (high_ <= 32768 || low_ >= 32768 || (low_ >= 16384 && high_ <= 49152)) {
            if (!payload_.skip(1)) throw "truncated MPEG-H arithmetic code"sv;
            const unsigned origin = high_ <= 32768 ? 0 : low_ >= 32768 ? 32768 : 16384;
            low_ = 2 * (low_ - origin);
            high_ = 2 * (high_ - origin);
            code_ = 2 * (code_ - origin) + (preview_.remaining_bits() ? read(preview_, 1) : 0);
        }
        return value;
    }
};

void magnitudes(BitReader& bits, std::span<double> bins) {
    Arithmetic arithmetic(bits);
    // Independence clears the cross-frame context. Only three recent
    // pairs in this window contribute to the remaining context.
    std::array<unsigned, 3> history{};
    for (unsigned i = 0; i < bins.size(); i += 2) {
        unsigned context = history[2];
        if (i >= 8 && history[0] + history[1] + history[2] < 5) context += 1 << 16;
        unsigned level = 0;
        unsigned msb;
        while ((msb = arithmetic.symbol(model(context + (std::min(level, 7u) << 17)))) == 16) {
            if (++level > 11) throw "unsupported MPEG-H spectral magnitude"sv;
        }
        if (level && !msb) break; // ARITH_STOP
        unsigned a = msb & 3, b = msb >> 2;
        for (unsigned k = 0; k < level; ++k) {
            const auto tail = arithmetic.symbol(ff_aac_ac_lsb_cdfs[!a ? 1 : !b ? 0 : 2]);
            a = 2 * a + (tail & 1);
            b = 2 * b + (tail >> 1);
        }
        history = {history[1], history[2], std::min(15u, a + b + 1)};
        bins[i] = a;
        bins[i + 1] = b;
    }
}

void channel(BitReader& bits, unsigned bands, Spectrum& spectrum) {
    int scale = static_cast<int>(read(bits, 8));
    if (read(bits, 3)) throw "unsupported MPEG-H LTPF or alias symmetry"sv;
    std::array<double, max_bands> levels;
    for (unsigned band = 0; band < bands; ++band) {
        if (band) scale += scale_delta(bits);
        if (scale < 0 || scale > 255) throw "invalid MPEG-H scale factor"sv;
        levels[band] = std::exp2((scale - 100) * .25);
    }
    const auto* offsets = ff_swb_offset_1024[3]; // 48 kHz
    spectrum.fill(0);
    if (bands) magnitudes(bits, std::span(spectrum).first(offsets[bands]));
    for (unsigned band = 0; band < bands; ++band) {
        for (unsigned k = offsets[band]; k < offsets[band + 1]; ++k) {
            auto& q = spectrum[k];
            if (q != 0) q = (read(bits, 1) ? q : -q) * std::cbrt(q) * levels[band];
        }
    }
    if (read(bits, 1)) throw "unsupported MPEG-H FAC"sv;
}

void pair(BitReader bits, Spectrum& left, Spectrum& right) {
    if (read(bits, 2)) throw "unsupported MPEG-H time-domain core"sv;
    if (read(bits, 1)) throw "unsupported MPEG-H TNS"sv;
    if (!read(bits, 1) || read(bits, 3)) throw "unsupported MPEG-H window configuration"sv;
    const auto first = read(bits, 6);
    const auto second = read(bits, 1) ? first : read(bits, 6);
    const auto bands = std::max(first, second);
    if (bands > max_bands) throw "invalid MPEG-H max_sfb"sv;
    const auto mode = read(bits, 2);
    if (mode == 3) throw "unsupported MPEG-H complex stereo prediction"sv;
    std::array<bool, max_bands> ms;
    for (unsigned band = 0; band < bands; ++band)
        ms[band] = mode == 2 || (mode == 1 && read(bits, 1));
    if (read(bits, 1)) throw "unsupported MPEG-H common LTPF"sv;
    channel(bits, first, left);
    channel(bits, second, right);
    if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
        throw "invalid MPEG-H frame padding"sv;

    const auto* offsets = ff_swb_offset_1024[3];
    for (unsigned band = 0; band < bands; ++band) {
        if (!ms[band]) continue;
        for (unsigned k = offsets[band]; k < offsets[band + 1]; ++k) {
            const double mid = left[k], side = right[k];
            left[k] = mid + side;
            right[k] = mid - side;
        }
    }
}

struct FreePlan {
    void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
};
} // namespace

struct Cpe::State {
    std::unique_ptr<kiss_fft_state, FreePlan> plan{kiss_fft_alloc(2 * n, 1, nullptr, nullptr)};
    std::array<kiss_fft_cpx, n> pre;
    std::array<kiss_fft_cpx, 2 * n> post, input{}, output;
    std::array<Spectrum, 2> spectrum, overlap{};

    State() {
        if (!plan) throw std::bad_alloc();
        // IMDCT phase = pi/N * (t + shift) * (k + 1/2). The inverse
        // FFT supplies the t*k term, unscaled. Fold the sine window
        // and PCM normalization into the time-domain rotation.
        constexpr double step = std::numbers::pi / n;
        constexpr double shift = (n + 1) * .5;
        for (unsigned k = 0; k < n; ++k) {
            const double phase = step * shift * k;
            pre[k] = {std::cos(phase), std::sin(phase)};
        }
        for (unsigned t = 0; t < 2 * n; ++t) {
            const double phase = step * .5 * (t + shift);
            const double gain = std::sin(step * .5 * (t + .5)) / (32768 * n);
            post[t] = {gain * std::cos(phase), gain * std::sin(phase)};
        }
    }

    void synthesize(unsigned ch, std::span<float, 2 * n> pcm) noexcept {
        for (unsigned k = 0; k < n; ++k) {
            const double x = spectrum[ch][k];
            input[k] = {pre[k].r * x, pre[k].i * x};
        }
        kiss_fft(plan.get(), input.data(), output.data());
        const auto sample = [&](unsigned t) {
            return post[t].r * output[t].r - post[t].i * output[t].i;
        };
        for (unsigned t = 0; t < n; ++t) {
            pcm[2 * t + ch] = static_cast<float>(sample(t) + overlap[ch][t]);
            overlap[ch][t] = sample(n + t);
        }
    }
};

Cpe::Cpe() : state_(std::make_unique<State>()) {}
Cpe::~Cpe() = default;
Cpe::Cpe(Cpe&&) noexcept = default;
Cpe& Cpe::operator=(Cpe&&) noexcept = default;

void Cpe::reset() noexcept {
    state_->overlap = {};
}

std::string_view Cpe::decode(BitReader bits, std::span<float, 2 * n> interleaved) try {
    pair(bits, state_->spectrum[0], state_->spectrum[1]);
    state_->synthesize(0, interleaved);
    state_->synthesize(1, interleaved);
    return {};
} catch (std::string_view error) {
    return error;
}

} // namespace ooa::mpegh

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
extern const std::uint16_t* const ff_swb_offset_128[];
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
constexpr unsigned short_n = n / 8;
constexpr unsigned flank = (n - short_n) / 2;
constexpr unsigned long_bands = 49, short_bands = 14;
constexpr unsigned max_group_bands = std::max(long_bands, 8 * short_bands);
using Spectrum = std::array<double, n>;
using Context = std::array<std::uint8_t, n / 2>;
static_assert(std::is_same_v<kiss_fft_scalar, double>);

enum class Sequence { only_long = 0, long_start = 1, eight_short = 2, long_stop = 3, stop_start, initial };

bool short_head(Sequence sequence) {
    return sequence == Sequence::eight_short || sequence == Sequence::long_stop ||
           sequence == Sequence::stop_start;
}

bool short_tail(Sequence sequence) {
    return sequence == Sequence::eight_short || sequence == Sequence::long_start ||
           sequence == Sequence::stop_start;
}

struct History {
    Sequence sequence{Sequence::initial};
    std::array<Context, 2> channel{};
};

struct Windows {
    unsigned length;
    const std::uint16_t* offsets;
    unsigned groups{1};
    std::array<unsigned, 8> group{};
};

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

void magnitudes(BitReader& bits, std::span<double> bins, std::span<const std::uint8_t> previous,
                std::span<std::uint8_t> current) {
    // ISO/IEC 23003-3 §7.4.3. Every uncoded pair, including those after
    // ARITH_STOP or above max_sfb, contributes the context of (0, 0).
    std::ranges::fill(current, 1);
    if (bins.empty()) return;
    Arithmetic arithmetic(bits);
    for (unsigned i = 0; i < bins.size() / 2; ++i) {
        // Pack the three neighbours in the mapped previous window
        // above the last decoded pair.
        auto context = unsigned{previous[i]} << 8;
        if (i + 1 < previous.size()) context |= unsigned{previous[i + 1]} << 12;
        if (i) context |= (unsigned{previous[i - 1]} << 4) | current[i - 1];
        if (i > 3 && current[i - 3] + current[i - 2] + current[i - 1] < 5) context |= 1 << 16;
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
        current[i] = static_cast<std::uint8_t>(std::min(15u, a + b + 1));
        bins[2 * i] = a;
        bins[2 * i + 1] = b;
    }
}

void channel(BitReader& bits, const Windows& windows, unsigned bands, bool independent,
             std::span<const std::uint8_t> previous, std::span<std::uint8_t> current,
             Spectrum& spectrum) {
    int scale = static_cast<int>(read(bits, 8));
    if (read(bits, 1)) throw "unsupported MPEG-H LTPF"sv;
    if (!independent && windows.length == n && read(bits, 1)) throw "unsupported MPEG-H FDP"sv;
    if (read(bits, independent ? 2 : 1)) throw "unsupported MPEG-H alias symmetry"sv;
    std::array<double, max_group_bands> levels;
    for (unsigned i = 0; i < windows.groups * bands; ++i) {
        if (i) scale += scale_delta(bits);
        if (scale < 0 || scale > 255) throw "invalid MPEG-H scale factor"sv;
        levels[i] = std::exp2((scale - 100) * .25);
    }

    // ISO/IEC 23003-3 Table 34 and §7.4.3. A reset applies to window
    // zero only. Remap the last window by the ratio of transform sizes.
    const bool reset = independent || read(bits, 1);
    Context mapped{};
    auto prior = std::span(mapped).first(current.size());
    if (!reset) {
        if (previous.size() == current.size()) {
            std::ranges::copy(previous, prior.begin());
        } else {
            for (unsigned i = 0; i < current.size(); ++i)
                prior[i] = previous[i * previous.size() / current.size()];
        }
    }
    const auto* offsets = windows.offsets;
    spectrum.fill(0);
    for (unsigned w = 0; w < n / windows.length; ++w) {
        auto bins = std::span(spectrum).subspan(w * windows.length, offsets[bands]);
        if (w) std::ranges::copy(current, prior.begin());
        magnitudes(bits, bins, prior, current);
        for (unsigned band = 0; band < bands; ++band) {
            const double level = levels[windows.group[w] * bands + band];
            for (unsigned k = offsets[band]; k < offsets[band + 1]; ++k) {
                auto& q = bins[k];
                if (q != 0) q = (read(bits, 1) ? q : -q) * std::cbrt(q) * level;
            }
        }
    }
    if (read(bits, 1)) throw "unsupported MPEG-H FAC"sv;
}

void pair(BitReader bits, bool independent, const History& previous, History& current,
          std::array<Spectrum, 2>& spectra) {
    if (read(bits, 2)) throw "unsupported MPEG-H time-domain core"sv;
    if (read(bits, 1)) throw "unsupported MPEG-H TNS"sv;
    if (!read(bits, 1)) throw "unsupported MPEG-H window configuration"sv;
    // ISO/IEC 23003-3 Tables 93 and 138. Sequence 1 uses the previous
    // right slope to distinguish LONG_START from STOP_START.
    auto& sequence = current.sequence;
    sequence = static_cast<Sequence>(read(bits, 2));
    if (read(bits, 1)) throw "unsupported MPEG-H window shape"sv;
    if (sequence == Sequence::long_start && short_tail(previous.sequence)) sequence = Sequence::stop_start;
    if (previous.sequence != Sequence::initial && short_tail(previous.sequence) != short_head(sequence))
        throw "invalid MPEG-H window transition"sv;

    const bool shorts = sequence == Sequence::eight_short;
    Windows windows = shorts ? Windows{short_n, ff_swb_offset_128[3]} : Windows{n, ff_swb_offset_1024[3]};
    const unsigned width = shorts ? 4 : 6;
    const auto first = read(bits, width);
    if (shorts) {
        for (unsigned w = 1; w < 8; ++w) {
            if (!read(bits, 1)) ++windows.groups;
            windows.group[w] = windows.groups - 1;
        }
    }
    const auto second = read(bits, 1) ? first : read(bits, width);
    const auto bands = std::max(first, second);
    if (bands > (shorts ? short_bands : long_bands)) throw "invalid MPEG-H max_sfb"sv;
    const auto mode = read(bits, 2);
    if (mode == 3) throw "unsupported MPEG-H complex stereo prediction"sv;
    std::array<bool, max_group_bands> ms;
    for (unsigned i = 0; i < windows.groups * bands; ++i)
        ms[i] = mode == 2 || (mode == 1 && read(bits, 1));
    if (read(bits, 1)) throw "unsupported MPEG-H common LTPF"sv;
    const auto prior_length = previous.sequence == Sequence::eight_short ? short_n : n;
    for (unsigned ch = 0; ch < 2; ++ch)
        channel(bits, windows, ch ? second : first, independent,
                std::span(previous.channel[ch]).first(prior_length / 2),
                std::span(current.channel[ch]).first(windows.length / 2), spectra[ch]);
    if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
        throw "invalid MPEG-H frame padding"sv;

    auto& [left, right] = spectra;
    for (unsigned w = 0; w < n / windows.length; ++w) {
        const unsigned base = w * windows.length;
        for (unsigned band = 0; band < bands; ++band) {
            if (!ms[windows.group[w] * bands + band]) continue;
            for (unsigned k = base + windows.offsets[band]; k < base + windows.offsets[band + 1]; ++k) {
                const double mid = left[k], side = right[k];
                left[k] = mid + side;
                right[k] = mid - side;
            }
        }
    }
}

struct FreePlan {
    void operator()(kiss_fft_cfg plan) const noexcept { kiss_fft_free(plan); }
};

template<unsigned length>
struct Imdct {
    using Window = std::array<kiss_fft_cpx, 2 * length>;
    static constexpr double step = std::numbers::pi / length;
    static constexpr double shift = (length + 1) * .5;
    std::unique_ptr<kiss_fft_state, FreePlan> plan{kiss_fft_alloc(2 * length, 1, nullptr, nullptr)};
    std::array<kiss_fft_cpx, length> pre;
    Window post{window(length)}, input{}, output;

    Imdct() {
        if (!plan) throw std::bad_alloc();
        // IMDCT phase = pi/N * (t + shift) * (k + 1/2). The inverse
        // FFT supplies the t*k term, unscaled.
        for (unsigned k = 0; k < length; ++k) {
            const double phase = step * shift * k;
            pre[k] = {std::cos(phase), std::sin(phase)};
        }
    }

    // Fold the two window slopes and PCM normalization into the final
    // rotation. A 128-sample slope on a long transform is centred between
    // 448 zeros and 448 ones (reversed on the second half).
    static Window window(unsigned slope) {
        Window weights;
        for (unsigned t = 0; t < 2 * length; ++t) {
            const double phase = step * .5 * (t + shift);
            double position = t + .5;
            if (slope != length) {
                const auto distance = std::min(t, 2 * length - 1 - t);
                position = std::clamp(distance + .5 - (length - slope) / 2, 0., double(slope));
            }
            const double gain = std::sin(std::numbers::pi / slope * .5 * position) / (32768 * length);
            weights[t] = {gain * std::cos(phase), gain * std::sin(phase)};
        }
        return weights;
    }

    void add(std::span<const double> bins, std::span<double> block,
             const Window& left, const Window& right) noexcept {
        for (unsigned k = 0; k < length; ++k) {
            const double x = bins[k];
            input[k] = {pre[k].r * x, pre[k].i * x};
        }
        kiss_fft(plan.get(), input.data(), output.data());
        for (unsigned t = 0; t < 2 * length; ++t) {
            const auto weight = (t < length ? left : right)[t];
            block[t] += weight.r * output[t].r - weight.i * output[t].i;
        }
    }
};
} // namespace

struct Cpe::State {
    Imdct<n> long_fft;
    Imdct<short_n> short_fft;
    Imdct<n>::Window transition{Imdct<n>::window(short_n)};
    std::array<Spectrum, 2> spectrum, overlap{};
    History history;

    void synthesize(unsigned ch, std::span<float, 2 * n> pcm) noexcept {
        std::array<double, 2 * n> block{};
        const auto sequence = history.sequence;
        if (sequence == Sequence::eight_short) {
            for (unsigned base = 0; base < n; base += short_n) {
                short_fft.add(std::span(spectrum[ch]).subspan(base, short_n),
                              std::span(block).subspan(flank + base, 2 * short_n),
                              short_fft.post, short_fft.post);
            }
        } else {
            long_fft.add(spectrum[ch], block, short_head(sequence) ? transition : long_fft.post,
                         short_tail(sequence) ? transition : long_fft.post);
        }
        for (unsigned t = 0; t < n; ++t) {
            pcm[2 * t + ch] = static_cast<float>(block[t] + overlap[ch][t]);
            overlap[ch][t] = block[n + t];
        }
    }
};

Cpe::Cpe() : state_(std::make_unique<State>()) {}
Cpe::~Cpe() = default;
Cpe::Cpe(Cpe&&) noexcept = default;
Cpe& Cpe::operator=(Cpe&&) noexcept = default;

void Cpe::reset() noexcept {
    state_->overlap = {};
    state_->history = {};
}

std::string_view Cpe::decode(BitReader bits, std::span<float, 2 * n> interleaved, bool independent) try {
    History current;
    pair(bits, independent, state_->history, current, state_->spectrum);
    state_->history = current;
    state_->synthesize(0, interleaved);
    state_->synthesize(1, interleaved);
    return {};
} catch (std::string_view error) {
    return error;
}

} // namespace ooa::mpegh

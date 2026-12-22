// SPDX-License-Identifier: Apache-2.0
#include "cpe.hpp"
#include "oam.hpp"
#include "hoa.hpp"

#include <kiss_fft.h>
#ifdef OOA_HAVE_MPEGH_FDP
#include <ooa_mpegh_fdp.hpp>
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numbers>
#include <type_traits>
#include <utility>

extern "C" {
#include <libavutil/mathematics.h>

// Read-only tables in the pinned FFmpeg 9.0.2 static libavcodec (aactab.c).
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

#ifdef OOA_HAVE_MPEGH_FDP
// Frequency-domain prediction covers the first 132 lines of a 48 kHz
// long transform, which is also the end of scale-factor band 19.
constexpr unsigned fdp_lines = 132;

// The two preceding integer reconstructions of each predicted line,
// in units of 2^-9 of the dequantized spectrum.
struct FdpHistory {
    std::array<std::int16_t, fdp_lines> previous{}, earlier{};
};
#endif

struct ChannelHistory {
    Sequence sequence{Sequence::initial};
    bool kbd{};
    Context context{};
#ifdef OOA_HAVE_MPEGH_FDP
    FdpHistory fdp{};
#endif
};
struct Signal {
    ChannelHistory history, pending;
    Spectrum spectrum, overlap{};
};

struct Prediction {
    double real{}, imag{};
};

// Two adjacent scale-factor bands share one coefficient. Only the final
// group carries over. Either prediction direction may follow, so keep both
// reconstructed spectra, including when the current frame uses plain L/R.
struct StereoHistory {
    using Coefficients = std::array<Prediction, (long_bands + 1) / 2>;
    Coefficients previous{}, pending{};
    Spectrum left{}, right{};
};

struct Windows {
    unsigned length;
    const std::uint16_t* offsets;
    Sequence code;
    bool kbd;
    unsigned bands;
    unsigned groups{1};
    std::array<unsigned, 8> group{};
};

unsigned read(BitReader& bits, unsigned width) {
    std::uint64_t value;
    if (!bits.read(width, value)) throw "truncated MPEG-H channel element"sv;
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
// consumed range. Only that preview may extend past the element or AU with zeros.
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

// ISO/IEC 23003-3 §7.8, ISO/IEC 14496-3 §4.6.9. Each filter covers a
// descending range of scale-factor bands in a single transform.
struct Tns {
    struct Filter {
        unsigned base, bottom, top, order;
        bool reverse;
        std::array<double, 15> reflection;
    };
    std::array<Filter, 8> filters{}; // Up to three per long AU, or one per short transform.
    unsigned count{};

    void parse(BitReader& bits, const Windows& windows) {
        const bool shorts = windows.length == short_n;
        for (unsigned base = 0; base < n; base += windows.length) {
            const auto number = read(bits, shorts ? 1 : 2);
            if (!number) continue;
            const unsigned resolution = 3 + read(bits, 1);
            unsigned top = shorts ? short_bands : long_bands;
            for (unsigned i = 0; i < number; ++i) {
                auto& f = filters[count++];
                f.base = base;
                f.top = top;
                top -= std::min(top, read(bits, shorts ? 4 : 6));
                f.bottom = top;
                f.order = read(bits, shorts ? 3 : 4);
                if (!f.order) continue;
                f.reverse = read(bits, 1);
                // Compression shortens the transmitted signed integer.
                // The inverse quantizer uses the original resolution.
                const unsigned width = resolution - read(bits, 1);
                for (unsigned j = 0; j < f.order; ++j) {
                    int q = static_cast<int>(read(bits, width));
                    if (q >= (1 << (width - 1))) q -= 1 << width;
                    const int divisor = (1 << resolution) + (q < 0 ? 1 : -1);
                    f.reflection[j] = std::sin(std::numbers::pi * q / divisor);
                }
            }
        }
    }

    void apply(const Windows& windows, Spectrum& spectrum) const {
        // Table 136 at 48 kHz. Even a common filter has a per-channel limit.
        const auto limit = std::min(windows.bands, windows.length == short_n ? 14u : 40u);
        for (unsigned i = 0; i < count; ++i) {
            const auto& f = filters[i];
            if (!f.order) continue;
            const unsigned first = f.base + windows.offsets[std::min(f.bottom, limit)];
            const unsigned end = f.base + windows.offsets[std::min(f.top, limit)];
            // All-pole synthesis lattice. Retain the backward errors across
            // bins of this filter only, avoiding a high-order LPC expansion.
            std::array<double, 16> delay{};
            for (unsigned k = first; k < end; ++k) {
                auto& sample = spectrum[f.reverse ? end - 1 - (k - first) : k];
                for (unsigned j = f.order; j > 0; --j) {
                    const double r = f.reflection[j - 1];
                    sample -= r * delay[j - 1];
                    delay[j] = delay[j - 1] + r * sample;
                }
                delay[0] = sample;
            }
        }
    }
};

#ifdef OOA_HAVE_MPEGH_FDP
// ISO/IEC 23008-3 frequency-domain prediction, in the integer form shared
// by the Fraunhofer and Ittiam decoders. Every FD channel updates its
// history, even without the tool. Prediction applies to the coded spectrum
// of this channel, before TNS and before any M/S or stereo prediction.
void predict(const Windows& windows, std::span<const int> scales, std::span<const int, fdp_lines> quant,
             int spacing, const FdpHistory& prior, FdpHistory& next, Spectrum& spectrum) {
    // 64 q^(4/3) up to q = 181, and 2^((j + 1) / 4) for scale factor 121 + j.
    static const auto power = [] {
        std::array<std::uint32_t, 182> table;
        for (unsigned q = 0; q < table.size(); ++q)
            table[q] = static_cast<std::uint32_t>(std::lround(64 * q * std::cbrt(q)));
        return table;
    }();
    static const auto gain = [] {
        std::array<std::uint32_t, 63> table;
        for (unsigned j = 0; j < table.size(); ++j)
            table[j] = static_cast<std::uint32_t>(std::lround(std::exp2((j + 1) * .25)));
        return table;
    }();
    next = {}; // Lines without a new value restart from zero.
    if (windows.length != n || !windows.bands) return;
    const auto* offsets = windows.offsets;
    unsigned active = windows.bands;
    std::int32_t harmonic = 0;
    if (offsets[active] > fdp_lines) {
        // Limit the update to whole bands, ending exactly at line 132.
        active = 0;
        while (offsets[active] < fdp_lines) ++active;
        // The flag of a narrower spectrum is parsed but predicts nothing.
        if (spacing >= 0) {
            const std::int32_t value = 894 / 3 - spacing;
            harmonic = (894 * 512 + value) / (2 * value); // Harmonic spacing in 1/256 lines.
        }
    }
    const unsigned end = offsets[active];
    std::array<std::int32_t, fdp_lines> estimate{};
    if (harmonic) {
        // Track the harmonic grid. Lines within 1.5 bins of the current
        // harmonic use its second-order predictor. The taps are Q15 and
        // |s1| + |s2| <= 67584, so the sum stays within 32-bit range.
        std::int32_t position = -128, update = 256, s1 = 0, s2 = 0;
        for (unsigned i = 0; i < end; ++i) {
            const auto line = static_cast<std::int32_t>(256 * i);
            if (std::abs(line - position) < 384) {
                const auto sum = std::int64_t{s1} * prior.previous[i] + std::int64_t{s2} * prior.earlier[i];
                const auto rounded = static_cast<std::int32_t>((std::abs(sum) + 16384) >> 15);
                estimate[i] = sum < 0 ? -rounded : rounded;
            }
            if (line == update) {
                position += harmonic;
                auto phase = position & 255;
                if (phase > 128) phase = 256 - phase;
                s1 = fdp_s1[phase];
                s2 = fdp_s2[phase];
                if (!((position >> 8) & 1)) s1 = -s1;
                update = 256 + ((position + 128) >> 8) * 256;
            }
        }
    }
    for (unsigned band = 0; band < active; ++band) {
        const int j = scales[band] - 121;
        const std::uint32_t factor = j < 0 ? 0 : j > 62 ? 65536 : gain[j];
        for (unsigned i = offsets[band]; i < offsets[band + 1]; ++i) {
            const auto q = quant[i];
            auto x = static_cast<std::int32_t>((512 + power[std::min(std::abs(q), 181)] * factor) >> 10);
            if (q < 0) x = -x;
            next.earlier[i] = prior.previous[i];
            next.previous[i] = static_cast<std::int16_t>(std::clamp(x + estimate[i], -31775, 31775));
        }
    }
    for (unsigned i = 0; i < end; ++i) spectrum[i] += 512. * estimate[i];
}
#endif

void channel(BitReader& bits, const Windows& windows, int scale, bool independent, Tns* tns,
             Signal& signal, bool lfe) {
    const auto bands = windows.bands;
    if (read(bits, 1)) throw "unsupported MPEG-H LTPF"sv;
#ifdef OOA_HAVE_MPEGH_FDP
    int spacing = -1;
    std::array<int, max_group_bands> scales;
    std::array<int, fdp_lines> quant{};
#endif
    if (!independent && windows.length == n && read(bits, 1)) {
        if (lfe) throw "invalid MPEG-H LFE FDP"sv;
#ifdef OOA_HAVE_MPEGH_FDP
        spacing = static_cast<int>(read(bits, 8));
#else
        throw "unsupported MPEG-H FDP"sv;
#endif
    }
    if (read(bits, independent ? 2 : 1)) throw "unsupported MPEG-H alias symmetry"sv;
    std::array<double, max_group_bands> levels;
    for (unsigned i = 0; i < windows.groups * bands; ++i) {
        if (i) scale += scale_delta(bits);
        if (scale < 0 || scale > 255) throw "invalid MPEG-H scale factor"sv;
#ifdef OOA_HAVE_MPEGH_FDP
        scales[i] = scale;
#endif
        levels[i] = std::exp2((scale - 100) * .25);
    }
    if (tns) tns->parse(bits, windows);

    // ISO/IEC 23003-3 Table 34 and §7.4.3. A reset applies to window
    // zero only. Remap the last window by the ratio of transform sizes.
    const auto prior_length = signal.history.sequence == Sequence::eight_short ? short_n : n;
    const auto previous = std::span(signal.history.context).first(prior_length / 2);
    const auto current = std::span(signal.pending.context).first(windows.length / 2);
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
    auto& spectrum = signal.spectrum;
    spectrum.fill(0);
    for (unsigned w = 0; w < n / windows.length; ++w) {
        auto bins = std::span(spectrum).subspan(w * windows.length, offsets[bands]);
        if (w) std::ranges::copy(current, prior.begin());
        magnitudes(bits, bins, prior, current);
        for (unsigned band = 0; band < bands; ++band) {
            const double level = levels[windows.group[w] * bands + band];
            for (unsigned k = offsets[band]; k < offsets[band + 1]; ++k) {
                auto& q = bins[k];
                if (q == 0) continue;
                const bool positive = read(bits, 1);
#ifdef OOA_HAVE_MPEGH_FDP
                if (windows.length == n && k < fdp_lines) quant[k] = positive ? int(q) : -int(q);
#endif
                q = (positive ? q : -q) * std::cbrt(q) * level;
            }
        }
    }
    if (read(bits, 1)) throw "unsupported MPEG-H FAC"sv;
#ifdef OOA_HAVE_MPEGH_FDP
    static constexpr FdpHistory empty{};
    predict(windows, scales, quant, spacing, independent ? empty : signal.history.fdp, signal.pending.fdp, spectrum);
#endif
}

unsigned read_bands(BitReader& bits, bool shorts) {
    const auto bands = read(bits, shorts ? 4 : 6);
    if (bands > (shorts ? short_bands : long_bands)) throw "invalid MPEG-H max_sfb"sv;
    return bands;
}

Windows read_windows(BitReader& bits) {
    const auto code = static_cast<Sequence>(read(bits, 2));
    const bool kbd = read(bits, 1);
    const bool shorts = code == Sequence::eight_short;
    Windows windows{shorts ? short_n : n, shorts ? ff_swb_offset_128[3] : ff_swb_offset_1024[3],
                    code, kbd, read_bands(bits, shorts)};
    if (shorts) {
        for (unsigned w = 1; w < 8; ++w) {
            if (!read(bits, 1)) ++windows.groups;
            windows.group[w] = windows.groups - 1;
        }
    }
    return windows;
}

// ISO/IEC 23003-3 Tables 93 and 138. A common code describes the new
// transform. Each channel still joins its own preceding slope.
Sequence transition(Sequence previous, Sequence code) {
    if (code == Sequence::long_start && short_tail(previous)) return Sequence::stop_start;
    if (previous != Sequence::initial && short_tail(previous) != short_head(code))
        throw "invalid MPEG-H window transition"sv;
    return code;
}

void read_signal(BitReader& bits, bool independent, Signal& s, Tns* tns, Windows& w,
                 bool common, bool lfe = false) {
    const auto gain = static_cast<int>(read(bits, 8));
    if (!common) w = read_windows(bits);
    if (lfe && w.code != Sequence::only_long) throw "invalid MPEG-H LFE window"sv;
    s.pending.sequence = transition(s.history.sequence, w.code);
    s.pending.kbd = w.kbd;
    channel(bits, w, gain, independent, tns, s, lfe);
}

// An LFE element has neither core_mode nor tns_data_present. A normal
// single-channel element can also carry the signal for an LFE speaker.
void single(BitReader& bits, bool independent, Signal& s, bool lfe) {
    if (!lfe && read(bits, 1)) throw "unsupported MPEG-H time-domain core"sv;
    const bool filter = !lfe && read(bits, 1);
    Tns tns;
    Windows w{};
    read_signal(bits, independent, s, filter ? &tns : nullptr, w, false, lfe);
    if (filter) tns.apply(w, s.spectrum);
}

// ISO/IEC 23003-3 §7.9.3.2. The kernel's common I0(pi * alpha) divisor
// cancels. Its final endpoint I0(0) = 1 belongs only in the denominator.
template<unsigned length, unsigned alpha = length == short_n ? 6 : 4>
const auto& kbd_rise() {
    static const auto weights = [] {
        std::array<double, length> rise;
        constexpr double beta = std::numbers::pi * alpha;
        double sum = 0;
        for (unsigned i = 0; i < length; ++i) {
            const double x = 2. * i / length - 1;
            sum += av_bessel_i0(beta * std::sqrt(1 - x * x));
            rise[i] = sum;
        }
        for (auto& value : rise) value = std::sqrt(value / (sum + 1));
        return rise;
    }();
    return weights;
}

// ISO/IEC 23003-3:2020 §7.7.2.3.1, Tables 129–130. Project the window
// products onto sine and cosine modes to obtain the two seven-tap MDST
// kernels. Antisymmetry (current) and symmetry (previous) leave four lags.
struct MdstFilter {
    std::array<double, 4> current{}, previous{};

    // The filter prototype uses N=1024 and KBD alpha=4 even for a
    // shortened transition slope. EIGHT_SHORT shares ONLY_LONG's filters.
    template<unsigned slope>
    static MdstFilter project(bool kbd) {
        constexpr unsigned pad = (n - slope) / 2;
        const auto& rise = kbd_rise<slope, 4>();
        Spectrum edge;
        for (unsigned t = 0; t < n; ++t) {
            if (t < pad) edge[t] = 0;
            else if (t >= pad + slope) edge[t] = 1;
            else edge[t] = kbd ? rise[t - pad]
                               : std::sin(std::numbers::pi * .5 * (t - pad + .5) / slope);
        }
        MdstFilter sums;
        for (unsigned t = 0; t < n; ++t) {
            const double phase = std::numbers::pi * (t + .5 - n * .5) / n;
            for (unsigned d = 0; d <= 3; ++d) {
                sums.current[d] += edge[t] * edge[t] * std::sin(d * phase);
                sums.previous[d] += edge[t] * edge[n - 1 - t] * std::cos(d * phase);
            }
        }
        return sums;
    }

    static MdstFilter make(Sequence sequence, bool head, bool tail) {
        static const std::array full{project<n>(false), project<n>(true)};
        static const std::array compact{project<short_n>(false), project<short_n>(true)};
        const auto& a = (sequence == Sequence::long_stop || sequence == Sequence::stop_start
                         ? compact : full)[head];
        const auto& b = (sequence == Sequence::long_start || sequence == Sequence::stop_start
                         ? compact : full)[tail];
        // The MDCT half-block phase changes the sign of even lags on
        // the rising edge. Round only the combined taps to six decimals.
        const auto tap = [](double sum) { return std::round(sum * (1e6 / n)) / 1e6; };
        MdstFilter filter;
        for (unsigned d = 0; d <= 3; ++d) {
            filter.current[d] = tap(b.current[d] + (d % 2 ? a.current[d] : -a.current[d]));
            filter.previous[d] = tap(a.previous[d]);
        }
        return filter;
    }

    double estimate(unsigned k, std::span<const double> now, std::span<const double> prior) const {
        double odd = 0, even = prior.empty() ? 0 : previous[0] * prior[k];
        for (unsigned d = 1; d <= 3; ++d) {
            // Reflect around the half-sample boundaries of this transform.
            const auto lo = k >= d ? k - d : d - 1 - k;
            const auto hi = k + d < now.size() ? k + d : 2 * now.size() - 1 - k - d;
            odd += current[d] * (now[hi] - now[lo]);
            if (!prior.empty()) even += previous[d] * (prior[hi] + prior[lo]);
        }
        return odd + (k % 2 ? even : -even);
    }
};

// ISO/IEC 23003-3 §7.7.2. M/S is the same sum and difference with no
// prediction term, but signals its mask once per SFB instead of per pair.
struct Stereo {
    struct Band {
        bool used{};
        Prediction alpha;
    };
    std::array<Band, max_group_bands> data{};
    unsigned bands{}, stride{1}, count{};
    double sign{1};
    bool complex{}, use_previous{};

    void parse(BitReader& bits, bool independent, const Windows& w, unsigned right_bands,
               const Signal& a, const Signal& b, StereoHistory& history) {
        const auto mode = read(bits, 2);
        if (!mode) return;
        bands = std::max(w.bands, right_bands);
        stride = mode == 3 ? 2 : 1;
        count = (bands + stride - 1) / stride;
        const bool all = mode == 2 || (mode == 3 && read(bits, 1));
        for (auto& band : std::span(data).first(w.groups * count))
            band.used = all || read(bits, 1);
        if (mode != 3) return;
        sign = read(bits, 1) ? -1 : 1;
        complex = read(bits, 1);
        use_previous = complex && !independent && read(bits, 1);
        const bool time = !independent && read(bits, 1);
        const auto matches = [&](const Signal& s) {
            return (s.history.sequence == Sequence::eight_short) == (w.code == Sequence::eight_short);
        };
        const bool same_length = matches(a) && matches(b);
        if (use_previous && !same_length) throw "invalid MPEG-H prediction transform length"sv;
        if (time && same_length)
            std::copy_n(history.previous.begin(), count, history.pending.begin());
        for (unsigned g = 0; g < w.groups; ++g) {
            Prediction prior;
            for (unsigned i = 0; i < count; ++i) {
                auto& band = data[g * count + i];
                // Prediction uses the opposite sign to a scale-factor
                // delta. Keep integer steps until inverse quantization.
                const auto base = time ? history.pending[i] : prior;
                prior.real = band.used ? base.real - scale_delta(bits) : 0;
                prior.imag = band.used && complex ? base.imag - scale_delta(bits) : 0;
                history.pending[i] = prior;
                band.alpha = {prior.real * .1, prior.imag * .1};
            }
        }
    }

    void apply(const Windows& win, Signal& a, Signal& b, const StereoHistory& history) const {
        auto& left = a.spectrum;
        auto& right = b.spectrum;
        Spectrum downmix, preceding;
        std::span<const double> prior;
        if (use_previous) {
            for (unsigned k = n - win.length; k < n; ++k)
                preceding[k] = .5 * (history.left[k] + sign * history.right[k]);
            prior = std::span(preceding).last(win.length);
        }
        bool head = a.history.sequence == Sequence::initial ? win.kbd : a.history.kbd;
        for (unsigned w = 0; w < n / win.length; ++w) {
            const unsigned base = w * win.length;
            const auto group = std::span(data).subspan(win.group[w] * count, count);
            auto now = std::span(downmix).subspan(base, win.length);
            MdstFilter filter;
            if (complex) {
                // Unselected neighbours still contribute to the MDST.
                std::copy_n(left.begin() + base, win.length, now.begin());
                for (unsigned sfb = 0; sfb < bands; ++sfb) {
                    if (group[sfb / stride].used) continue;
                    for (unsigned k = win.offsets[sfb]; k < win.offsets[sfb + 1]; ++k)
                        now[k] = .5 * (left[base + k] + sign * right[base + k]);
                }
                filter = MdstFilter::make(a.pending.sequence, head, win.kbd);
            }
            for (unsigned i = 0; i < count; ++i) {
                const auto& band = group[i];
                if (!band.used) continue;
                const auto end = base + win.offsets[std::min(bands, (i + 1) * stride)];
                for (unsigned k = base + win.offsets[i * stride]; k < end; ++k) {
                    const double x = left[k];
                    double predicted = right[k] - band.alpha.real * x;
                    if (complex) predicted -= band.alpha.imag * filter.estimate(k - base, now, prior);
                    left[k] = x + predicted;
                    right[k] = sign * (x - predicted);
                }
            }
            // Every subsequent short transform uses its direct predecessor.
            prior = now;
            head = win.kbd;
        }
    }
};

void pair(BitReader& bits, bool independent, Signal& a, Signal& b, StereoHistory& history) {
    if (read(bits, 2)) throw "unsupported MPEG-H time-domain core"sv;
    const bool tns_active = read(bits, 1);
    const bool common_window = read(bits, 1);
    std::array<Windows, 2> windows{};
    Stereo stereo;
    history.pending = {};
    if (common_window) {
        windows[0] = read_windows(bits);
        windows[1] = windows[0];
        if (!read(bits, 1)) windows[1].bands = read_bands(bits, windows[0].length == short_n);
        stereo.parse(bits, independent, windows[0], windows[1].bands, a, b, history);
    }
    if (read(bits, 1)) throw "unsupported MPEG-H common LTPF"sv;
    std::array<Tns, 2> tns;
    std::array<bool, 2> separate{};
    bool tns_on_lr = false;
    if (tns_active) {
        const bool common_tns = common_window && read(bits, 1);
        tns_on_lr = read(bits, 1);
        if (common_tns) {
            tns[0].parse(bits, windows[0]);
            tns[1] = tns[0];
        } else if (read(bits, 1)) {
            separate.fill(true);
        } else {
            separate[read(bits, 1)] = true;
        }
    }
    read_signal(bits, independent, a, separate[0] ? &tns[0] : nullptr, windows[0], common_window);
    read_signal(bits, independent, b, separate[1] ? &tns[1] : nullptr, windows[1], common_window);
    auto& left = a.spectrum;
    auto& right = b.spectrum;
    const auto filter = [&] {
        tns[0].apply(windows[0], left);
        tns[1].apply(windows[1], right);
    };
    // tns_on_lr orders filtering relative to stereo. With separate windows
    // there is no stereo transform, so both orders apply each filter once.
    if (!stereo.bands) {
        if (tns_active) filter();
        return;
    }
    if (tns_active && !tns_on_lr) filter();
    stereo.apply(windows[0], a, b, history);
    if (tns_on_lr) filter();
    // Alternating pred_dir can feed an amplified residual back through
    // the MDST across many AUs. Limit that recursive spectrum before
    // committing either channel's history or converting the PCM to float.
    if (stereo.use_previous) {
        const auto in_range = [](double x) { return std::abs(x) <= std::numeric_limits<float>::max(); };
        if (!std::ranges::all_of(left, in_range) || !std::ranges::all_of(right, in_range))
            throw "unsupported MPEG-H stereo prediction range"sv;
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
    Window input{}, output;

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
    template<unsigned slope = length>
    static auto make_windows() {
        std::array<Window, 2> weights;
        const auto& rise = kbd_rise<slope>();
        for (unsigned t = 0; t < 2 * length; ++t) {
            const double phase = step * .5 * (t + shift);
            const auto distance = std::min(t, 2 * length - 1 - t);
            constexpr unsigned pad = (length - slope) / 2;
            const double position = slope == length ? t + .5
                : std::clamp(distance + .5 - pad, 0., double(slope));
            const double sine = std::sin(std::numbers::pi / slope * .5 * position);
            const double kbd = distance < pad ? 0 : distance >= pad + slope ? 1 : rise[distance - pad];
            const auto rotate = [phase](double gain) {
                gain /= 32768 * length;
                return kiss_fft_cpx{gain * std::cos(phase), gain * std::sin(phase)};
            };
            weights[0][t] = rotate(sine);
            weights[1][t] = rotate(kbd);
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
// Unfragmented extension payloads use byte lengths even when channel
// elements carry bit lengths. Keep the metadata history unchanged until
// the remaining spectra and alignment bits have also been checked.
BitReader extension(BitReader& frame, unsigned default_bytes) {
    if (!read(frame, 1)) throw "unsupported missing MPEG-H metadata element"sv;
    unsigned length = default_bytes;
    if (!read(frame, 1)) {
        length = read(frame, 8);
        if (length == 255) length = 253 + read(frame, 16);
    }
    if (!length) throw "invalid MPEG-H metadata length"sv;
    auto bits = frame;
    if (!frame.skip(length * 8)) throw "truncated MPEG-H metadata payload"sv;
    (void)bits.limit(length * 8);
    return bits;
}

} // namespace

struct FdChannels::State {
    State(std::vector<FdElement> plan, bool lengths) : elements(std::move(plan)), element_lengths(lengths) {
        std::size_t count = elements.size();
        for (const auto& e : elements) count += e.type == MpeghChannelElement::Type::pair;
        signals.resize(count);
        pairs.resize(count - elements.size());
    }

    std::vector<FdElement> elements;
    bool element_lengths;
    std::vector<Signal> signals; // Indexed by output slot, even for shifted pairs.
    std::vector<StereoHistory> pairs; // In CPE transmission order.
    Imdct<n> long_fft;
    Imdct<short_n> short_fft;
    void synthesize(std::size_t ch, std::span<float> pcm) noexcept {
        auto& s = signals[ch];
        const auto& current = s.pending;
        // Only the first transform inherits the last AU's trailing shape.
        // On entry both slopes use the transmitted window_shape.
        const bool head = s.history.sequence == Sequence::initial ? current.kbd : s.history.kbd;
        const bool tail = current.kbd;
        std::array<double, 2 * n> block{};
        const auto sequence = current.sequence;
        if (sequence == Sequence::eight_short) {
            static const auto windows = Imdct<short_n>::make_windows();
            for (unsigned base = 0; base < n; base += short_n) {
                short_fft.add(std::span(s.spectrum).subspan(base, short_n),
                              std::span(block).subspan(flank + base, 2 * short_n),
                              windows[base ? tail : head], windows[tail]);
            }
        } else {
            static const auto windows = Imdct<n>::make_windows();
            static const auto transition = Imdct<n>::make_windows<short_n>();
            long_fft.add(s.spectrum, block, (short_head(sequence) ? transition : windows)[head],
                         (short_tail(sequence) ? transition : windows)[tail]);
        }
        for (unsigned t = 0; t < n; ++t) {
            pcm[signals.size() * t + ch] = static_cast<float>(block[t] + s.overlap[t]);
            s.overlap[t] = block[n + t];
        }
        s.history = current;
    }
};

FdChannels::FdChannels(std::vector<FdElement> elements, bool element_lengths)
    : state_(std::make_unique<State>(std::move(elements), element_lengths)) {}
FdChannels::~FdChannels() = default;
FdChannels::FdChannels(FdChannels&&) noexcept = default;
FdChannels& FdChannels::operator=(FdChannels&&) noexcept = default;

void FdChannels::reset() noexcept {
    for (auto& p : state_->pairs) p = {};
    for (auto& s : state_->signals) {
        s.overlap = {};
        s.history = {};
    }
}

std::string_view FdChannels::decode(BitReader bits, std::span<float> interleaved,
                                    bool independent, ObjectMetadata* oam, HoaAmbience* hoa) try {
    auto& signals = state_->signals;
    if (interleaved.size() != n * (hoa ? hoa->channels() : signals.size())) return "invalid MPEG-H PCM extent";
    std::optional<BitReader> metadata;
    if (hoa) metadata = extension(bits, hoa->default_bytes());
    auto stereo = state_->pairs.begin();
    for (std::size_t i = 0; i < state_->elements.size(); ++i) {
        if (oam && i == oam->preceding_elements()) metadata = extension(bits, oam->default_bytes());
        // mpegh3daFrame: only SCE, CPE and LFE carry a 16-bit bit count.
        // Limit the arithmetic preview as well as the consumed payload.
        std::optional<BitReader> bounded;
        if (state_->element_lengths) {
            const auto length = read(bits, 16);
            bounded = bits;
            if (!bits.skip(length)) return "truncated MPEG-H channel element";
            (void)bounded->limit(length);
        }
        auto& payload = bounded ? *bounded : bits;
        const auto& e = state_->elements[i];
        if (e.type == MpeghChannelElement::Type::pair)
            pair(payload, independent, signals[e.first], signals[e.second], *stereo++);
        else
            single(payload, independent, signals[e.first], e.type == MpeghChannelElement::Type::lfe);
        if (bounded && bounded->remaining_bits()) return "invalid MPEG-H channel element length";
    }
    if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
        return "invalid MPEG-H frame padding";
    if (hoa) hoa->decode(*metadata, independent);
    else if (metadata) oam->decode(*metadata, independent);
    stereo = state_->pairs.begin();
    for (const auto& e : state_->elements) {
        if (e.type != MpeghChannelElement::Type::pair) continue;
        auto& p = *stereo++;
        p.previous = p.pending;
        p.left = signals[e.first].spectrum;
        p.right = signals[e.second].spectrum;
    }
    for (std::size_t ch = 0; ch < signals.size(); ++ch)
        state_->synthesize(ch, interleaved);
    if (hoa) hoa->synthesize(interleaved);
    return {};
} catch (std::string_view error) {
    return error;
}

} // namespace ooa::mpegh

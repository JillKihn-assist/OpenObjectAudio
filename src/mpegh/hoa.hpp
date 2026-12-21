// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../hoa_basis.hpp"
#include <ooa/bit_reader.hpp>

#include <array>
#include <bit>
#include <cmath>
#include <numbers>
#include <numeric>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

// Single-layer HOA. Reassignable transports precede the fixed virtual
// loudspeakers. The reconstructed components are ACN/N3D.
class HoaAmbience {
public:
    using Grid = std::span<const std::array<double, 3>>;
    [[nodiscard]] unsigned order() const noexcept { return order_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }

    // Both readers are bounded by the corresponding extension's byte count.
    [[nodiscard]] unsigned default_bytes() const noexcept { return default_bytes_; }
    [[nodiscard]] std::string_view configure(BitReader bits, unsigned profile_level, unsigned default_bytes,
                                             unsigned transports, Grid grid) try {
        // ISO/IEC 23008-3:2019/Amd.1, Table 188. For orders 1–3 both
        // escapedValue fields end after their first three bits.
        const auto order = read(bits, 3);
        if (order < 1 || order > 3 || (profile_level == 11 && order > 2)) return "unsupported MPEG-H HOA order";
        const auto count = (order + 1) * (order + 1);
        if (read(bits, 1) || read(bits, 1)) return "unsupported MPEG-H screen-relative or near-field HOA";
        const auto coded_minimum = read(bits, 3);
        if (!coded_minimum || coded_minimum > order + 1 || !read(bits, 1))
            return "unsupported MPEG-H HOA ambient order or layers";
        const auto minimum = coded_minimum - 1;
        const auto ambient = coded_minimum * coded_minimum;
        if (transports > count || transports < ambient || (minimum < order && transports == ambient))
            return "unsupported MPEG-H HOA transport channel count";
        read(bits, 4); // Spatial interpolation time and method select the vector window.
        if (read(bits, 2) == 3) return "invalid MPEG-H HOA vector length";
        const auto maximum = read(bits, 3);
        if (read(bits, 2) == 3) return "invalid MPEG-H HOA frame length";
        unsigned diff = 0;
        if (minimum < order) {
            diff = read(bits, ceil_log2(order - minimum + 1));
            if (diff > order - minimum) return "invalid MPEG-H HOA additional ambient order";
            // ISO/IEC 23008-9:2023 §5.18.9 specifies a strict upper bound.
            if (diff == order - minimum) return "unsupported MPEG-H HOA full ambient order extension";
        }
        // An extension with extra ACNs may carry only ambient residuals
        // and empty slots. Those use no external direction coordinates.
        if (minimum < order && !diff && grid.empty()) return "unsupported MPEG-H HOA directional transports";
        read(bits, ceil_log2(ceil_log2(count + 1))); // NumVVecVqElementsBits
        if (minimum == 1 && read(bits, 1)) return "unsupported MPEG-H HOA phase decorrelation";
        // ISO/IEC 23008-9:2023 §5.34.2.16. No directions use scale factors here.
        const auto prediction = read(bits, 2);
        if ((profile_level == 11 && prediction > 1) || (profile_level == 12 && prediction > 2))
            return "invalid MPEG-H HOA prediction count for level";
        read(bits, 4);
        if (read(bits, 2) || read(bits, 2)) return "unsupported MPEG-H HOA subbands";
        padding(bits);
        order_ = order;
        channels_ = count;
        transports_ = transports;
        grid_ = grid;
        slots_.resize(transports - ambient);
        fixed_ = ambient;
        additional_ = (coded_minimum + diff) * (coded_minimum + diff) - ambient;
        matrix_ = projection(minimum);
        default_bytes_ = default_bytes;
        max_exp_ = static_cast<int>(maximum);
        // The minimum exponent is -ceil(log2(1.5 * count)).
        const auto bias = ceil_log2((3 * count + 1) / 2);
        bias_ = static_cast<int>(bias);
        exp_bits_ = ceil_log2(maximum + bias + 1);
        reset();
        return {};
    } catch (std::string_view message) {
        return message;
    }

    // Called after the core syntax and the outer AU padding have passed.
    // The first AU after entry/reset is independent, as enforced by FdDecoder.
    void decode(BitReader bits, bool independent) {
        using namespace std::string_view_literals;
        const bool absolute = read(bits, 1);
        if (independent && !absolute) throw "invalid differential MPEG-H HOA entry"sv;
        auto next = gains_;
        std::array<Assignment, max_channels> assignments;
        std::array<bool, max_channels> assigned{};
        bool has_direction = false;
        for (unsigned ch = 0; ch < transports_; ++ch) {
            if (ch < slots_.size()) {
                const auto a = assignment(bits, absolute, slots_[ch].current);
                if (a.kind == Kind::ambient) {
                    if (assigned[a.index]) throw "unsupported duplicate MPEG-H HOA ambient assignment"sv;
                    assigned[a.index] = true;
                }
                has_direction |= a.kind == Kind::direction;
                assignments[ch] = a;
            }
            auto& gain = next[ch];
            const int previous = absolute ? static_cast<int>(read(bits, exp_bits_)) - bias_ : gain.last;
            int zeros = 0;
            while (!read(bits, 1)) {
                if (++zeros > 7) throw "unsupported MPEG-H HOA gain change"sv;
            }
            // Unary 1, 01, 001, 0001, ... represent 0, -1, +1, +2, ...
            const int delta = zeros == 0 ? 0 : zeros == 1 ? -1 : zeros - 1;
            const int last = previous - delta;
            if (previous > max_exp_ || last > max_exp_ || last < -bias_)
                throw "unsupported MPEG-H HOA gain range"sv;
            const bool immediate = read(bits, 1);
            gain = {immediate ? last : previous, last};
        }
        if (has_direction && read(bits, 1)) throw "unsupported MPEG-H HOA spatial prediction"sv;
        padding(bits);
        gains_ = next;
        // Absolute gain history is independent of the direction transition.
        for (std::size_t ch = 0; ch < slots_.size(); ++ch) update(slots_[ch], assignments[ch]);
    }

    // In-place on one complete 1024-sample interleaved AU, before truncation.
    void synthesize(std::span<float> interleaved) const noexcept {
        constexpr double a = std::numbers::sqrt2;
        constexpr double b = std::numbers::sqrt3;
        // FD wrote densely packed transport frames. Expand backwards so the
        // output stride can grow without overwriting any unread transport.
        for (unsigned i = 1024; i-- > 0;) {
            const auto* frame = interleaved.data() + transports_ * i;
            const double window = 0.75 + 0.25 * std::cos(std::numbers::pi * i / 1023.);
            Row input;
            for (unsigned ch = 0; ch < transports_; ++ch) {
                const auto& g = gains_[ch];
                double value = std::ldexp(static_cast<double>(frame[ch]), -g.first);
                if (g.last != g.first) value *= std::pow(window, g.last - g.first);
                input[ch] = value;
            }
            Row mixed{};
            const auto ambient = std::span(input).subspan(slots_.size(), fixed_);
            if (ambient.size() == 1) {
                mixed[0] = ambient[0];
            } else if (ambient.size() == 4) {
                // Tetrahedron: zenith, then sin(elevation)=-1/3 at azimuths
                // 0, +120, -120 degrees. N3D basis [1, sqrt(3) * (y,z,x)].
                const double top = ambient[0], front = ambient[1], left = ambient[2], right = ambient[3];
                const auto lower = front + left + right;
                mixed[0] = top + lower;
                mixed[1] = a * (left - right);
                mixed[2] = b * top - lower / b;
                mixed[3] = a / b * (2. * front - left - right);
            } else {
                for (unsigned acn = 0; acn < ambient.size(); ++acn)
                    mixed[acn] = std::inner_product(ambient.begin(), ambient.end(), matrix_[acn].begin(), 0.);
            }
            if (!slots_.empty()) {
                const double fade = 0.5 - 0.5 * std::cos(std::numbers::pi * i / 1024.);
                for (std::size_t ch = 0; ch < slots_.size(); ++ch) {
                    const auto& slot = slots_[ch];
                    if (slot.current.kind == Kind::ambient) {
                        // Even in transition frames the transport is the ACN
                        // residual itself. Only the directional terms interpolate.
                        mixed[slot.current.index] += input[ch];
                    } else if (slot.current.kind == Kind::direction) {
                        for (unsigned acn = 0; acn < channels_; ++acn)
                            mixed[acn] += input[ch] * (slot.from[acn] + fade * (slot.to[acn] - slot.from[acn]));
                    }
                }
            }
            auto* out = interleaved.data() + channels_ * i;
            for (unsigned acn = 0; acn < channels_; ++acn) out[acn] = static_cast<float>(mixed[acn]);
        }
    }

    void reset() noexcept {
        gains_ = {};
        for (auto& slot : slots_) slot = {};
    }

private:
    static constexpr unsigned max_channels = 16;
    using Row = std::array<double, max_channels>;
    struct Gain { int first, last; };
    enum class Kind { empty, direction, ambient };
    struct Assignment { Kind kind{}; unsigned index{}; bool releasing{}; };
    struct Slot { Assignment current; Row from{}, to{}; };
    std::array<Gain, max_channels> gains_{};
    Grid grid_;
    std::vector<Slot> slots_;
    std::span<const Row> matrix_;
    unsigned order_{}, channels_{}, transports_{}, fixed_{}, additional_{}, default_bytes_{}, exp_bits_{};
    int max_exp_{}, bias_{};

    struct Direction { double azimuth, elevation; };

    static Row column(unsigned order, Direction direction) noexcept {
        Row scratch, values{};
        const detail::N3dBasis basis(order, direction.azimuth, direction.elevation, scratch);
        unsigned acn = 0;
        for (int n = 0; n <= static_cast<int>(order); ++n)
            for (int m = -n; m <= n; ++m) values[acn++] = basis(static_cast<unsigned>(n), m);
        return values;
    }

    Assignment assignment(BitReader& bits, bool absolute, Assignment prior) const {
        using namespace std::string_view_literals;
        const auto type = read(bits, 2);
        if (type == 0) {
            const auto id = read(bits, 10);
            // The 900-point index space is part of the bitstream even when
            // the build omits the direction coordinates.
            const auto limit = grid_.empty() ? 900u : grid_.size();
            if (id > limit) throw "invalid MPEG-H HOA direction index"sv;
            if (grid_.empty()) throw "unsupported MPEG-H HOA directional transport without nodes"sv;
            return {Kind::direction, id};
        }
        if (type == 1) throw "unsupported MPEG-H HOA vector transport"sv;
        if (type == 3) return {};
        if (!additional_) throw "invalid MPEG-H HOA ambient assignment without coefficients"sv;

        // AddAmbHoaInfoChannel. A zero bit copies the preceding ACN.
        // A one signals release or, after a release, carries a new ACN.
        bool releasing = false;
        if (absolute) {
            const auto state = read(bits, 2);
            if (state == 3) throw "invalid MPEG-H HOA ambient transition state"sv;
            releasing = state == 2;
        } else {
            const bool transition = read(bits, 1);
            if (!transition && prior.kind != Kind::ambient) throw "invalid MPEG-H HOA ambient continuation"sv;
            if (prior.kind == Kind::ambient && (!transition || !prior.releasing))
                return {Kind::ambient, prior.index, transition};
        }
        const auto index = read(bits, ceil_log2(additional_));
        if (index >= additional_) throw "invalid MPEG-H HOA ambient index"sv;
        return {Kind::ambient, fixed_ + index, releasing};
    }

    // An explicit zero direction can retain the last column for one
    // frame. An empty or reallocated slot drops the direction immediately.
    void update(Slot& d, Assignment next) const noexcept {
        const auto previous = d.current.kind == Kind::direction ? d.current.index : 0u;
        d.current = next;
        if (next.kind != Kind::direction) return;
        const auto id = next.index;
        d.from = d.to;
        if (id && id != previous) {
            const auto& [x, y, z] = grid_[id - 1];
            constexpr double degrees = 180 / std::numbers::pi;
            d.to = column(order_, {std::atan2(y, x) * degrees, std::atan2(z, std::hypot(x, y)) * degrees});
        } else if (!previous) {
            d.to = {};
        }
        if (!previous) d.from = d.to;
    }

    // Evaluate each transport direction once, then mix the slots in ACN order.
    template<unsigned order, std::size_t N>
    static std::array<Row, N> make_matrix(const Direction (&directions)[N]) noexcept {
        static_assert(N == (order + 1) * (order + 1));
        std::array<Row, N> matrix{};
        for (unsigned ch = 0; ch < N; ++ch) {
            const auto values = column(order, directions[ch]);
            for (unsigned acn = 0; acn < N; ++acn) matrix[acn][ch] = values[acn];
        }
        return matrix;
    }

    // Fliege–Maier nodes in transport order, degrees left and up. Directions
    // recovered from the ambient encoder transform and checked against the
    // 9- and 16-node cubatures (docs/formats/mpegh-main.md). The transform
    // uses the directions alone, without the integration weights.
    static std::span<const Row> projection(unsigned order) noexcept {
        if (order <= 1) return {};
        if (order == 2) {
            static const auto second = make_matrix<2>({
                {0., 90.}, {0., -45.279536071},
                {-112.109473043, 20.810250719}, {112.109593254, 20.810247516},
                {-112.109457724, -48.379488099}, {-179.999948462, 0.559082182},
                {112.109577521, -48.379526946}, {39.369293228, 14.044832080},
                {-39.369126273, 14.044902095}
            });
            return second;
        }
        static const auto third = make_matrix<3>({
            {0., 90.}, {0., 41.063778501},
            {64.165956830, -26.423221582}, {-14.486210400, -59.261594235},
            {66.210227805, 28.199531452}, {116.910929442, -9.500334314},
            {-79.135828535, -26.423174203}, {15.509526797, -9.500351501},
            {-126.289796041, 0.109778216}, {131.623727980, 37.454804521},
            {-160.596133470, 37.454804465}, {172.515059222, -11.039711736},
            {123.467745101, -61.825361189}, {-36.399341386, 0.109765942},
            {-81.344563511, 35.341976131}, {-141.411287796, -50.840044538}
        });
        return third;
    }

    static unsigned ceil_log2(unsigned value) noexcept {
        return static_cast<unsigned>(std::bit_width(value - 1));
    }

    static unsigned read(BitReader& bits, unsigned width) {
        using namespace std::string_view_literals;
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated MPEG-H HOA metadata"sv;
        return static_cast<unsigned>(value);
    }

    static void padding(BitReader& bits) {
        using namespace std::string_view_literals;
        if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
            throw "invalid MPEG-H HOA metadata padding"sv;
    }
};

} // namespace ooa::mpegh

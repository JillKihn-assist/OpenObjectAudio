// SPDX-License-Identifier: Apache-2.0
#include "ajoc_matrix.hpp"
#include "../qmf_bands.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>
#include <cmath>
#include <string_view>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

unsigned field(BitReader& bits, unsigned width = 1) {
    std::uint64_t value;
    if (!bits.read(width, value)) throw "truncated AC-4 A-JOC matrix"sv;
    return static_cast<unsigned>(value);
}

int symbol(BitReader& bits, unsigned book) {
    int node = static_cast<int>(ajoc::roots[book]);
    do {
        node = ajoc::tree[node][field(bits)];
    } while (node >= 0);
    return -1 - node;
}

struct Control {
    bool present{};
    unsigned bands{};
    bool coarse{};
    std::array<bool, max_ajoc_inputs + max_ajoc_decorr> columns{};
};

// Part 2 §§5.7.3.2–3, Tables A.1–12. DF wraps within the quantizer.
// DT uses a signed difference from the previous target on the same grid.
void decode_row(BitReader& bits, const AjocLayout& layout, const Control& control,
                bool frequency_only, AjocState::Predictor& previous, AjocMatrix& matrix, unsigned o) {
    const auto inputs = matrix.dry.columns;
    const double step = control.coarse ? 205. / 1024 : 205. / 2048;
    const auto starts = band_starts(control.bands);
    for (unsigned ch = 0; ch < inputs + layout.count; ++ch) {
        const bool wet = ch >= inputs;
        const int levels = wet ? (control.coarse ? 21 : 41) : (control.coarse ? 51 : 101);
        const unsigned book = (wet ? 6u : 0u) + !control.coarse;
        auto& q = previous.values[ch];
        if (!control.columns[ch]) {
            q.fill(static_cast<std::int16_t>(levels / 2));
            continue;
        }
        if (!frequency_only && field(bits)) {
            if (previous.bands != control.bands || previous.coarse != control.coarse)
                throw "unsupported AC-4 A-JOC time delta without matching predictor"sv;
            for (unsigned b = 0; b < control.bands; ++b) {
                q[b] += static_cast<std::int16_t>(symbol(bits, 4 + book) - (levels - 1));
                if (q[b] < 0 || q[b] >= levels) throw "invalid AC-4 A-JOC time delta"sv;
            }
        } else {
            q[0] = static_cast<std::int16_t>(symbol(bits, book));
            for (unsigned b = 1; b < control.bands; ++b)
                q[b] = static_cast<std::int16_t>((q[b - 1] + symbol(bits, 2 + book)) % levels);
        }
        auto& gains = wet ? matrix.wet[o * layout.count + ch - inputs] : matrix.dry[o][ch];
        for (unsigned b = 0; b < control.bands; ++b) {
            if (wet && !layout.enabled[ch - inputs] && q[b] != levels / 2)
                throw "unsupported AC-4 A-JOC nonzero gain on disabled decorrelator"sv;
            const int end = b + 1 < control.bands ? starts[b + 1] : 64;
            std::fill(gains.begin() + starts[b], gains.begin() + end, (q[b] - levels / 2) * step);
        }
    }
    previous.bands = control.bands;
    previous.coarse = control.coarse;

    // Pseudocode 18: accumulate |wet|^T dry at each target, before
    // interpolation. Expand each object's own band grid onto the shared QMF grid.
    for (unsigned d = 0; d < layout.count; ++d) {
        const auto& wet = matrix.wet[o * layout.count + d];
        for (unsigned ch = 0; ch < inputs; ++ch)
            for (unsigned sb = 0; sb < wet.size(); ++sb)
                matrix.pre[d][ch][sb] += std::abs(wet[sb]) * matrix.dry[o][ch][sb];
    }
}
} // namespace

AjocFrame read_ajoc_matrix(BitReader& bits, unsigned upmix, AjocState& state, bool allow_wet,
                           unsigned slots, unsigned inputs) {
    AjocFrame frame;
    auto& layout = frame.layout;
    layout.count = field(bits, 3);
    if (layout.count && !allow_wet) throw "unsupported AC-4 A-JOC decorrelators"sv;
    for (unsigned d = 0; d < layout.count; ++d) layout.enabled[d] = field(bits);
    if (state.layout && *state.layout != layout)
        throw "unsupported AC-4 A-JOC decorrelator layout change"sv;
    std::vector<Control> controls(upmix);
    for (auto& c : controls) c.present = field(bits);
    const auto count = field(bits, 2);
    if (count > 2) throw "invalid AC-4 A-JOC data point count"sv;
    frame.points.resize(count);
    for (unsigned i = 0; i < count; ++i) {
        auto& point = frame.points[i];
        point.start = field(bits, 5);
        point.length = field(bits, 6) + 1;
        if (point.start >= slots || (i && point.start <= frame.points[i - 1].start))
            throw "invalid AC-4 A-JOC data point position"sv;
        point.matrix.dry.resize(upmix, inputs);
        point.matrix.wet.resize(upmix * layout.count);
        point.matrix.pre.resize(layout.count, inputs);
    }

    for (auto& c : controls) {
        if (!count || !c.present) continue;
        constexpr unsigned bands[]{23, 15, 12, 9, 7, 5, 3, 1};
        c.bands = bands[field(bits, 3)];
        c.coarse = field(bits);
        const bool sparse = field(bits);
        for (unsigned ch = 0; ch < inputs; ++ch) c.columns[ch] = !sparse || field(bits);
        // §6.2.5.3 sends every wet column in dense mode. Only sparse
        // masks omit the bits for disabled decorrelators.
        for (unsigned d = 0; d < layout.count; ++d)
            c.columns[inputs + d] = !sparse || (layout.enabled[d] && field(bits));
    }

    // §6.2.5.3 carries this bit even with no new data points.
    const bool no_dt = field(bits);
    if (!count) {
        if (!std::ranges::equal(controls, state.previous, [](const auto& c, const auto& previous) {
                return c.present == (previous.bands != 0);
            }))
            throw "unsupported AC-4 A-JOC continuation without matching controls"sv;
        return frame;
    }
    auto next = state.previous;
    if (next.size() != upmix) next.assign(upmix, {});
    for (unsigned o = 0; o < upmix; ++o) {
        const auto& c = controls[o];
        if (!c.present) {
            next[o] = {}; // Inactive targets have zero gain on every input.
        } else {
            for (unsigned dp = 0; dp < count; ++dp)
                decode_row(bits, layout, c, !dp && no_dt, next[o], frame.points[dp].matrix, o);
        }
    }
    state.layout = layout;
    state.previous = std::move(next);
    return frame;
}

} // namespace ooa::ac4

// SPDX-License-Identifier: Apache-2.0
#include "ajoc_matrix.hpp"
#include "../qmf_bands.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>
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
    std::array<bool, 5> columns{};
};

// Part 2 §§5.7.3.2–3, Tables A.1–6. DF wraps within the quantizer.
// DT uses a signed difference from the previous target on the same grid.
void decode_row(BitReader& bits, const Control& control, bool frequency_only,
                AjocState::Predictor& previous, AjocRow& row) {
    const int levels = control.coarse ? 51 : 101;
    const unsigned fine = !control.coarse;
    const double step = control.coarse ? 205. / 1024 : 205. / 2048;
    const auto starts = band_starts(control.bands);
    for (unsigned ch = 0; ch < row.size(); ++ch) {
        auto& q = previous.values[ch];
        if (!control.columns[ch]) {
            q.fill(levels / 2);
            continue;
        }
        if (!frequency_only && field(bits)) {
            if (previous.bands != control.bands || previous.levels != levels)
                throw "unsupported AC-4 A-JOC time delta without matching predictor"sv;
            for (unsigned b = 0; b < control.bands; ++b) {
                q[b] += symbol(bits, 4 + fine) - (levels - 1);
                if (q[b] < 0 || q[b] >= levels) throw "invalid AC-4 A-JOC time delta"sv;
            }
        } else {
            q[0] = symbol(bits, fine);
            for (unsigned b = 1; b < control.bands; ++b)
                q[b] = (q[b - 1] + symbol(bits, 2 + fine)) % levels;
        }
        for (unsigned b = 0; b < control.bands; ++b) {
            const int end = b + 1 < control.bands ? starts[b + 1] : 64;
            std::fill(row[ch].begin() + starts[b], row[ch].begin() + end, (q[b] - levels / 2) * step);
        }
    }
    previous.bands = control.bands;
    previous.levels = levels;
}
} // namespace

AjocFrame read_ajoc_matrix(BitReader& bits, unsigned upmix, AjocState& state) {
    if (field(bits, 3)) throw "unsupported AC-4 A-JOC decorrelators"sv;
    std::vector<Control> controls(upmix);
    for (auto& c : controls) c.present = field(bits);
    const auto count = field(bits, 2);
    if (count > 2) throw "invalid AC-4 A-JOC data point count"sv;
    AjocFrame frame;
    frame.points.resize(count);
    for (unsigned i = 0; i < count; ++i) {
        auto& point = frame.points[i];
        point.start = field(bits, 5);
        point.length = field(bits, 6) + 1;
        if (i && point.start <= frame.points[i - 1].start)
            throw "invalid AC-4 A-JOC data point position"sv;
        point.rows.resize(upmix);
    }

    for (auto& c : controls) {
        if (!count || !c.present) continue;
        constexpr unsigned bands[]{23, 15, 12, 9, 7, 5, 3, 1};
        c.bands = bands[field(bits, 3)];
        c.coarse = field(bits);
        const bool sparse = field(bits);
        for (auto& present : c.columns) present = !sparse || field(bits);
    }

    // §6.2.5.3 carries this bit even with no new data points.
    const bool no_dt = field(bits);
    auto next = state.previous;
    if (next.size() != upmix) next.assign(upmix, {});
    for (unsigned o = 0; o < upmix; ++o) {
        const auto& c = controls[o];
        if (!count) {
            if (state.previous.empty() || c.present != (next[o].bands != 0))
                throw "unsupported AC-4 A-JOC continuation without matching controls"sv;
        } else if (!c.present) {
            next[o] = {}; // Inactive targets have zero gain on every input.
        } else {
            for (unsigned dp = 0; dp < count; ++dp)
                decode_row(bits, c, !dp && no_dt, next[o], frame.points[dp].rows[o]);
        }
    }
    state.previous = std::move(next);
    return frame;
}

} // namespace ooa::ac4

// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/hd_objects.hpp"
#include "fixtures/dts_mode1.hpp"
#include <ooa/dts_access_unit.hpp>
#ifdef OOA_TEST_DCA
#include <ooa/dts_decoder.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using namespace dts_fixture;
using Order = std::array<unsigned, 5>;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

auto parse(const Bytes& data) {
    const auto unit = inspect_dts_access_unit(data, true);
    CHECK(unit.status == DtsProbeStatus::frame_ready);
    return dts::decode_hd_objects(unit.hd.assets[0].xll, std::span(data).subspan(unit.exss_offset));
}

// Vary a field while preserving the CRC. These vectors must fail the
// assignment or syntax check, independent of transmission errors.
Bytes rewrite(Bytes prefix, unsigned bit, unsigned width, unsigned value) {
    prefix.resize(prefix.size() - 2);
    for (unsigned i = 0; i < width; ++i) {
        auto& byte = prefix.at((bit + i) / 8);
        const auto mask = 128u >> ((bit + i) % 8);
        if ((value >> (width - 1 - i)) & 1) byte |= mask;
        else byte &= ~mask;
    }
    Bits changed;
    changed.data = std::move(prefix);
    changed.crc();
    return changed.data;
}

void components() {
    std::array<unsigned, 3> directions{100, 120, 140};
    do {
        const auto packet = mode1::packet(mode1::waveforms(mode1::lcr(directions), 3, 0));
        const auto ext = parse(packet);
        CHECK(ext.error.empty() && ext.declarations == 1 && ext.count == 3 && ext.position_mask == 0);
        CHECK(ext.fold == DtsHdFold::components && ext.expanded());
        for (unsigned c = 0; c < 3; ++c) {
            const unsigned column = directions[c] == 100 ? 1 : directions[c] == 120 ? 0 : 2;
            CHECK(ext.points[c].gains[column] == 1);
            CHECK(ext.points[c].azimuth == directions[c]);
        }
#ifdef OOA_TEST_DCA
        DtsDecoder reader(DtsPresentation::hd_expanded_sources);
        const auto pcm = reader.decode(packet);
        CHECK(pcm && pcm.hd_declarations == 1 && pcm.objects.size() == 3);
        for (unsigned t = 0; t < 512; ++t) {
            for (unsigned source = 0; source < 3; ++source) {
                const auto target = (directions[source] - 100) / 20;
                constexpr unsigned dest[]{0, 2, 1}; // -30, 0, +30 degrees.
                constexpr unsigned coded[]{1, 0, 2};
                const auto height = dest[target] == 2 ? 0 :
                    std::floor(mode1::sample(3 + dest[target], t, 0) * (23170. / 32768) + 0.5);
                const auto value = sample(coded[target], t) - height - mode1::sample(source, t, 0);
                CHECK(pcm.pcm[t * 12 + dest[target]] * 0x1p23 == value);
            }
        }
#endif
    } while (std::next_permutation(directions.begin(), directions.end()));

    const auto good = mode1::lcr();
    CHECK(good.size() == 52);
    for (const auto& bad : {mode1::lcr({100, 100, 140}), mode1::lcr({99, 120, 140}),
                            rewrite(good, 67, 20, 0), rewrite(good, 150, 2, 0),
                            rewrite(good, 214, 2, 3)}) {
        const auto ext = parse(mode1::packet(mode1::waveforms(bad, 3, 0)));
        CHECK(!ext.error.empty() && ext.count == 0);
    }
    CHECK(!parse(mode1::packet(mode1::waveforms(good, 1, 0))).error.empty());
}

// The metadata order changes every AU. Sources 0 and 4 carry position
// updates independently. The empty row on 3 and empty mask on 1 have
// zero contribution. Only index 4 carries the auxiliary record.
Bytes directory(const Order& order, unsigned positional, unsigned frame) {
    Bits b;
    b.put(32, 0xf14000d4); b.put(12, 0x302); b.put(12, 0x84b); b.put(8, 0);
    for (auto i : order) {
        b.put(3, 7); b.put(3, i); b.put(2, !(positional & (1u << i))); b.put(10, 0);
    }
    for (auto i : order) {
        const bool implicit = positional & (1u << i);
        if (implicit) b.put(4, i == 4 ? 5 : 1);
        else if (i == 3) b.put(7, 0x4a);
        else b.put(3, 0);
        b.put(7, i >= 3 ? 36 : 32); b.put(2, 3);
        mode1::coordinates(b, 80 + 10 * i + 3 * frame, 68);
        if (implicit) continue;
        b.put(2, i == 3 ? 0 : 2);
        if (i == 3) continue;
        b.put(8, i == 1 ? 0 : 6);
        if (i != 1) { b.put(6, 58); b.put(6, 46); }
    }
    b.put(1, 1);
    for (auto i : order) {
        b.put(1, i == 4);
        if (i == 4) {
            b.put(2, 0); b.put(5, 8); b.put(8, 128); b.put(2, 3); b.put(6, 61);
        }
    }
    b.put((8 - b.count % 8) % 8, 0);
    mode1::overhead(b, 55);
    return b.data;
}

constexpr Order orders[]{{4, 0, 3, 1, 2}, {0, 1, 3, 4, 2}, {3, 2, 1, 0, 4}};
constexpr unsigned modes[]{17, 3, 16};

Bytes reordered(unsigned frame, bool residual = false) {
    auto fields = directory(orders[frame], modes[frame], frame);
    return mode1::packet(mode1::waveforms(std::move(fields), 5, frame), residual);
}

void bindings() {
    for (unsigned i = 0; i < 3; ++i) {
        const auto ext = parse(reordered(i));
        CHECK(ext.error.empty() && ext.declarations == 5 && ext.count == 5 && ext.expanded());
        CHECK(ext.fold == DtsHdFold::mixed && ext.position_mask == modes[i]);
        for (unsigned j = 0; j < 5; ++j) {
            CHECK(ext.points[j].azimuth == 80 + j * 10 + 3 * i);
            CHECK(ext.points[j].auxiliary == (j == 4));
            for (unsigned t = 0; t < 512; ++t) CHECK(ext.objects.pcm[j][t] == mode1::sample(j, t, i));
        }
    }
    const auto good = directory(orders[0], modes[0], 0);
    for (const auto& bad : {rewrite(good, 67, 3, 5), rewrite(good, 67, 3, 0),
                            rewrite(good, 70, 2, 2), rewrite(good, 154, 4, 13)}) {
        const auto ext = parse(mode1::packet(mode1::waveforms(bad, 5, 0)));
        CHECK(!ext.error.empty() && !ext.count);
    }
    const auto pair = mode1::metadata(2, 0, 58, mode1::Mapping::position);
    CHECK(!parse(mode1::packet(mode1::waveforms(rewrite(pair, 100, 4, 9), 2, 0))).error.empty());
    for (unsigned mask : {0, 31}) {
        const auto ext = parse(mode1::packet(mode1::waveforms(directory(orders[0], mask, 0), 5, 0)));
        CHECK(ext.error.empty() && ext.position_mask == mask);
        CHECK(ext.fold == (mask ? DtsHdFold::position : DtsHdFold::explicit_rows));
        CHECK(!ext.mode1_v1());
    }
}

#ifdef OOA_TEST_DCA
void history() {
    DtsDecoder worker(DtsPresentation::hd_expanded_sources);
    CHECK(worker.decode(reordered(0)));
    CHECK(worker.decode(reordered(1)));
    const auto third = worker.decode(reordered(2));
    CHECK(third && third.hd_position_mask == 16 && third.hd_fold == DtsHdFold::mixed);
    // Source 4 used Mode 0 on the first AU at azimuth zero. After one
    // coded row, its next positional fold starts from the same C gain.
    for (unsigned t = 0; t < 512; ++t) {
        const double gain = 1 + (0.8250315785 - 1) * t / 512;
        const double expected = sample(0, t) - mode1::sample(4, t, 2) * gain;
        CHECK(std::abs(third.pcm[t * 12 + 2] * 0x1p23 - expected) < .001);
    }
    for (bool residual : {false, true}) {
        worker.reset();
        CHECK(worker.preroll(reordered(0, residual)));
        CHECK(worker.preroll(reordered(1)));
        CHECK(worker.decode(reordered(2)).pcm == third.pcm);
    }
    worker.reset();
    CHECK(worker.decode(reordered(1)));
    const auto short_run = worker.decode(reordered(2));
    CHECK(short_run && short_run.pcm != third.pcm);
    worker.reset();
    CHECK(worker.decode(reordered(0)));
    CHECK(worker.decode(mode1::packet(mode1::tail(2, 0, 58, mode1::Mapping::position))));
    CHECK(worker.decode(reordered(2)).pcm == short_run.pcm);
}
#endif
} // namespace

int main() {
    components();
    bindings();
#ifdef OOA_TEST_DCA
    history();
#endif
}

// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_xch.hpp"
#include "fixtures/dts_xll_buffer.hpp"

#include <array>
#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;
using dts::CoreDecoder;
using pbr::View;
constexpr auto lossless = CoreDecoder::Output::xll;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

Bytes stereo(unsigned number, bool residual) {
    Bytes body;
    append_sets(body, {{2, 0, 6, residual}}, 24, false, {}, [number](unsigned c, unsigned i) {
        return static_cast<int>(number * 10000 + 1024 * c + i);
    });
    return xll_frame(body, 1);
}

Bytes join(View a, View b) {
    Bytes result(a.begin(), a.end());
    result.insert(result.end(), b.begin(), b.end());
    return result;
}

// Start out of sync, acquire a sync after the tail of an old frame, and
// prime for two AUs. The next sync advertises a different cold-start delay.
// A complete preloaded frame must still play on the following Core clock.
void schedule() {
    const auto a = stereo(3, true), b = stereo(4, false), c = stereo(5, true);
    const auto lead = join(View(b).last(28), View(a).first(4));
    const auto middle = join(View(a).subspan(4), join(b, View(c).first(68)));
    const auto tail = View(c).subspan(68);
    const auto packets = std::array{
        pbr::packet(core(), View(b).last(16), {.channels=2, .sync=false}),
        pbr::packet(core(192, false, 8), lead, {.channels=2, .delay=2, .offset=28}),
        pbr::packet(core(192, false, 9), View(a).subspan(4, 8), {.channels=2, .sync=false}),
        pbr::packet(core(192, false, 10), View(middle).subspan(8),
                    {.channels=2, .delay=7, .offset=static_cast<unsigned>(a.size()-12)}),
        pbr::packet(core(192, false, 11), tail.first(4), {.channels=2, .sync=false}),
        pbr::packet(core(192, false, 12), tail.subspan(4), {.channels=2, .sync=false})};
    CoreDecoder reader(lossless), reference(lossless), base;
    for (unsigned i = 0; i < packets.size(); ++i) {
        const auto carrier = pbr::carrier(packets[i]);
        const auto low = base.decode(carrier);
        const auto full = reference.decode(pbr::packet(carrier, i == 3 ? a : i == 5 ? c : b, {.channels=2}));
        const auto actual = reader.decode(packets[i]);
        CHECK(low && full && actual && actual.compatibility_fallback == (i < 3));
        CHECK(actual.pcm == (i < 3 ? low.pcm : full.pcm));
        if (i == 3 || i == 5) {
            for (unsigned n = 0; n < 512; ++n)
                CHECK(actual.pcm[n*2] * 0x1p23f == low.pcm[n*2] * 0x1p23f + static_cast<float>(i * 10000 + n));
        }
    }
}

// An XCh reference contains Cs both as a coded channel and folded into
// the two surrounds. The ES compatibility mix removes the second copy.
void es_recovery() {
    const auto data = xll(8, 24, Heights::none);
    const auto lead = pbr::packet(xch(0), View(data).first(32), {.delay=1});
    const auto next = pbr::packet(xch(1), View(data).subspan(32), {.sync=false});
    CoreDecoder reader(lossless);
    const auto fallback = reader.decode(lead);
    const auto expected = CoreDecoder{CoreDecoder::Output::es}.decode(xch(0));
    CHECK(fallback && fallback.compatibility_fallback && fallback.profile == DtsPcmProfile::es);
    CHECK(fallback.speakers == expected.speakers && fallback.pcm == expected.pcm);
    const auto full = reader.decode(next);
    CHECK(full && !full.compatibility_fallback && full.channels == 8);
}

void independent() {
    const auto a = stereo(1, false), b = stereo(2, false);
    const auto lead = pbr::packet({}, View(a).first(8), {.channels=2, .delay=1});
    const auto rest = pbr::packet({}, join(View(a).subspan(8), View(b).first(8)),
                                  {.channels=2, .offset=static_cast<unsigned>(a.size()-8)});
    const auto end = pbr::packet({}, View(b).subspan(8), {.channels=2, .sync=false});
    dts::XllBedDecoder reader;
    CHECK(reader.preroll(lead).empty());
    const auto first = reader.decode(rest);
    const auto second = reader.decode(end);
    CHECK(first && second && first.pcm[0] == 10000 * 0x1p-23f && second.pcm[0] == 20000 * 0x1p-23f);
    reader.reset();
    CHECK(!reader.decode(lead));
    reader.reset();
    CHECK(reader.decode(pbr::packet({}, join(a, View(b).first(8)), {.channels=2})).pcm == first.pcm);
    CHECK(reader.decode(end).pcm == second.pcm);
}

void boundaries() {
    const auto frame = stereo(1, false);
    const auto head = View(frame).first(8), tail = View(frame).subspan(8);
    const auto lead = pbr::packet(core(), head, {.channels=2, .delay=1});
    const auto reject = [&](View suffix, pbr::Header h) {
        CoreDecoder reader(lossless);
        CHECK(reader.decode(lead));
        const auto failed = reader.decode(pbr::packet(core(), suffix, h));
        CHECK(!failed && failed.pcm.empty() && !reader.decode(lead));
        reader.reset();
        CHECK(reader.decode(pbr::packet(core(), frame, {.channels=2})));
    };
    reject(tail.first(tail.size()-1), {.channels=2, .sync=false}); // Due before complete.
    reject(join(tail, head), {.channels=2, .sync=false}); // Unannounced new frame.
    auto damaged = Bytes(tail.begin(), tail.end());
    damaged[4] ^= 1; // Common header CRC crossing the packet boundary.
    reject(damaged, {.channels=2, .sync=false});
    // A valid-looking sync word inside the preceding payload cannot
    // override the common header's declared frame extent.
    damaged.assign(tail.begin(), tail.end());
    std::ranges::copy(head, damaged.begin()+600);
    reject(damaged, {.channels=2, .offset=600});
    Bytes many;
    while (many.size() <= 16384) many.insert(many.end(), frame.begin(), frame.end());
    CHECK(!CoreDecoder{lossless}.decode(pbr::packet(core(), many, {.channels=2, .delay=1, .buffer_kib=16})));
    CHECK(!CoreDecoder{lossless}.decode(pbr::packet(core(), head, {.channels=2, .delay=1, .buffer_kib=0})));
}
} // namespace

int main() {
    schedule();
    es_recovery();
    independent();
    boundaries();
}

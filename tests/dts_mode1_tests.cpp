// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/mode1.hpp"
#include "fixtures/dts_mode1.hpp"
#include <ooa/dts_access_unit.hpp>

#ifdef OOA_TEST_DCA
#include <ooa/dts_decoder.hpp>
#include <cmath>
#endif

#include <stdexcept>

namespace {
using namespace ooa;
using namespace dts_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

auto parse(const Bytes& extension) {
    const auto data = mode1::packet(extension);
    const auto unit = inspect_dts_access_unit(data, true);
    CHECK(unit.status == DtsProbeStatus::frame_ready);
    return dts::decode_mode1(unit.hd.assets[0].xll, std::span(data).subspan(unit.exss_offset));
}

void geometry() {
    for (unsigned count : {1, 2, 4}) {
        for (unsigned frame : {0, 1}) {
            const auto decoded = parse(mode1::tail(count, frame));
            CHECK(decoded.error.empty() && decoded.count == count);
            CHECK(decoded.points[0].auxiliary == (count == 1));
            CHECK(decoded.objects.segments == 4 && decoded.heights.segments == 2);
            const auto scale = count == 2 ? 16 : 1;
            for (unsigned c = 0; c < count + 4; ++c) {
                const auto& plane = c < count ? decoded.objects.pcm[c] : decoded.heights.pcm[c - count];
                for (unsigned i = 0; i < 512; ++i)
                    CHECK(plane[i] == scale * mode1::sample(c, i, frame));
            }
        }
    }
}

void boundaries() {
    const auto valid = mode1::tail(4, 0);
    const auto marker = mode1::metadata(4, 0).size();
    const auto second = marker + mode1::layer(4, 0, 0, 24).size();
    const auto damage = [&](std::size_t at) {
        auto packet = valid;
        packet.at(at) ^= 1;
        const auto result = parse(packet);
        CHECK(!result.error.empty() && result.count == 0);
    };
    damage(marker - 1);
    for (const auto start : {marker, second}) {
        const auto common = start + 1;
        const auto set = common + (start == marker ? 13 : 14);
        const auto navi = set + (start == marker ? 10 : 16);
        damage(start);
        damage(common);
        damage(set - 1);
        damage(navi - 1);
        damage(navi);
    }
    damage(second - 1); // Inside layer 1 after the last segment.
    damage(valid.size() - 1); // Outer padding.
    for (auto cut : {marker, second, second + 16, valid.size() - 4}) {
        Bytes truncated(valid.begin(), valid.begin() + cut);
        while (truncated.size() % 4) truncated.push_back(0);
        CHECK(!parse(truncated).error.empty());
    }
    auto mismatched = mode1::metadata(1, 0);
    mode1::append(mismatched, mode1::layer(2, 0, 0, 24));
    mode1::append(mismatched, mode1::layer(4, 2, 0, 24));
    while (mismatched.size() % 4) mismatched.push_back(0);
    CHECK(parse(mismatched).error == "unsupported_dts_mode1_waveforms");
    for (unsigned code : {0, 62, 63}) {
        auto data = mode1::tail(1, 0, code);
        CHECK(parse(data).error == "unsupported_dts_mode1_fold_gain");
    }
}

#ifdef OOA_TEST_DCA
// Forward-mix four distinct overhead tracks and moving mono sources into a
// known 7.1 master. Work in coded order, independently of the decoder's map.
void recover_master(unsigned count) {
    DtsDecoder reader(DtsPresentation::hd_mode1_v1);
    for (unsigned frame : {0, 1}) {
        const auto signal = [&](unsigned c, unsigned t) {
            return mode1::sample(c, t, frame) * (count == 2 ? 16 : 1);
        };
        const auto mix = [&](unsigned c, unsigned t) {
            int value = sample(c, t);
            const auto add = [&](unsigned channel, unsigned source, double gain) {
                if (channel == c) value += static_cast<int>(std::floor(signal(source, t) * gain + 0.5));
            };
            if (frame) add(6, 0, 1);
            else {
                add(0, 0, 27571.0 / 32768);
                add(1, 0, 13818.0 / 32768);
                add(2, 0, 13818.0 / 32768);
            }
            if (count >= 2) add(frame ? 2 : 7, 1, 1);
            if (count == 4) {
                add(1, 2, 1);
                add(6, 3, frame ? 1642.0 / 32768 : 1);
                add(7, 3, frame ? 1 : 1843.0 / 32768);
            }
            constexpr unsigned pair[]{1, 2, 6, 7};
            for (unsigned i = 0; i < 4; ++i)
                add(pair[i], count + i, count == 1 ? 1 : 23170.0 / 32768);
            return value;
        };
        const auto packet = mode1::packet(mode1::tail(count, frame), false, mix);
        const auto out = reader.decode(packet);
        CHECK(out && out.channels == 12 && out.objects.size() == count);
        constexpr unsigned coded[]{1, 2, 0, 3, 4, 5, 6, 7};
        for (unsigned i = 0; i < 512; ++i) {
            for (unsigned c = 0; c < 8; ++c)
                CHECK(out.pcm[12 * i + c] * 0x1p23 == sample(coded[c], i));
            for (unsigned c = 0; c < 4; ++c)
                CHECK(out.pcm[12 * i + c + 8] * 0x1p23 == signal(count + c, i));
            for (unsigned c = 0; c < count; ++c)
                CHECK(out.objects[c].pcm[i] * 0x1p23 == signal(c, i));
        }
    }
}

void preroll() {
    const auto first = mode1::packet(mode1::tail(2, 0), true);
    const auto next = mode1::packet(mode1::tail(2, 1), true);
    DtsDecoder reader(DtsPresentation::hd_mode1_v1);
    CHECK(reader.decode(first).failure == DtsDecodeFailure::unsupported_heights);
    reader.reset();
    const auto cold = reader.preroll(first);
    CHECK(cold && cold.compatibility_fallback && cold.objects.empty() && !cold.standard_heights);
    const auto warmed = reader.decode(next);
    CHECK(warmed && warmed.objects.size() == 2 && warmed.standard_heights);
    reader.reset();
    CHECK(reader.decode(mode1::packet(mode1::tail(2, 0))));
    CHECK(reader.decode(next).pcm == warmed.pcm);
    auto bad = mode1::tail(2, 0);
    bad[mode1::metadata(2, 0).size() - 1] ^= 1;
    reader.reset();
    const auto corrupt = reader.preroll(mode1::packet(bad, true));
    CHECK(!corrupt && corrupt.failure == DtsDecodeFailure::heights && corrupt.pcm.empty());
    CHECK(DtsDecoder(DtsPresentation::compatibility_bed).decode(mode1::packet(bad)));
}
#endif
} // namespace

int main() {
    geometry();
    boundaries();
#ifdef OOA_TEST_DCA
    for (unsigned count : {1, 2, 4}) recover_master(count);
    preroll();
#endif
}

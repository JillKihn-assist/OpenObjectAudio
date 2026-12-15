// SPDX-License-Identifier: Apache-2.0
#include "../src/dts/core.hpp"
#include "fixtures/dts_audio.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>

namespace {
using namespace ooa;
using dts::CoreDecoder;
using namespace dts_fixture;
using enum SpeakerRole;
#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(#expr); } while (false)

void history() {
    CoreDecoder decoder;
    auto bytes = core();
    const auto cold = decoder.decode(bytes);
    CHECK(cold && cold.profile == DtsPcmProfile::core && cold.sample_rate == 48000 && cold.frames == 512);
    CHECK(cold.speakers == std::vector<SpeakerRole>({front_left, front_right}));
    const auto warm = decoder.decode(bytes);
    CHECK(warm && warm.pcm != cold.pcm);
    CHECK(decoder.decode(bytes).pcm == warm.pcm);
    // One 512-sample frame of silence flushes the bank.
    const auto tail = decoder.decode(core(192, false, 0));
    CHECK(tail && std::ranges::any_of(tail.pcm, [](float x) { return x != 0; }));
    CHECK(decoder.decode(bytes).pcm == cold.pcm);
    decoder.reset();
    for (std::size_t i = 0; i < bytes.size(); i += 2) std::swap(bytes[i], bytes[i + 1]);
    CHECK(decoder.decode(bytes).pcm == cold.pcm);

    const auto changed = decoder.decode(core(192, true));
    CHECK(!changed && changed.failure == DtsDecodeFailure::unsupported);
    decoder.reset();
    const auto surround = decoder.decode(core(192, true));
    CHECK(surround && surround.channels == 6);
    CHECK(surround.speakers == std::vector<SpeakerRole>({front_left, front_right, centre, lfe,
                                                         surround_left, surround_right}));
    constexpr std::array<float, 6> factors{2, 3, 1, 0, 4, 5};
    float peak = 0, sub = 0;
    for (unsigned i = 0; i < 512; ++i) {
        auto row = surround.pcm.data() + i * 6;
        peak = std::max(peak, std::abs(row[2]));
        sub = std::max(sub, std::abs(row[3]));
        for (unsigned ch = 0; ch < 6; ++ch) {
            if (ch != 3) CHECK(std::abs(row[ch] - factors[ch] * row[2]) < 0.0001f);
        }
    }
    CHECK(peak > 0.1f && peak < 0.2f && sub > 0.001f && sub < 0.01f);
}

void reject() {
    auto invalid = core();
    invalid[47] ^= 1; // First DSYNC, complete declared frame.
    CoreDecoder decoder;
    const auto broken = decoder.decode(invalid);
    CHECK(!broken && broken.failure == DtsDecodeFailure::corrupt);
    CHECK(!decoder.decode(core()));
    decoder.reset();
    auto ordinary = core();
    const auto extension = exss(2, 16, true);
    ordinary.insert(ordinary.end(), extension.begin(), extension.end());
    CHECK(decoder.decode(ordinary).pcm == CoreDecoder{}.decode(core()).pcm);
    decoder.reset();
    CHECK(!decoder.decode(exss()));
}
} // namespace

int main() {
    history();
    reject();
}

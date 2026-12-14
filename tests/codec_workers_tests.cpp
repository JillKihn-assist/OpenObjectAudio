// SPDX-License-Identifier: Apache-2.0
#include "../src/backends/ffmpeg_eac3_decoder.hpp"
#include "fixtures/dts_audio.hpp"
#include "fixtures/ffmpeg/mono_frame.hpp"

#include <ooa/dts_decoder.hpp>

#include <stdexcept>

// Exercise both adapters in a single link. The E-AC-3 observer needs its
// private hook while the DTS worker must retain a separate XLL history.
int main() {
    const auto eac3 = eac3_fixture::mono_with_joc_oamd();
    const auto dts = [](dts_fixture::Heights mode) {
        auto packet = dts_fixture::core(192, true);
        const auto exss = dts_fixture::exss(8, 24, true, true, 512, true, mode);
        packet.insert(packet.end(), exss.begin(), exss.end());
        return packet;
    };
    const auto start = dts(dts_fixture::Heights::original);
    const auto residual = dts(dts_fixture::Heights::residual_bed);
    ooa::FfmpegEac3Decoder observer;
    ooa::DtsDecoder decoder;
    ooa::DtsDecoder reference;
    const auto first = reference.decode(start);
    const auto second = reference.decode(residual);
    if (!first.standard_heights || !second.standard_heights || first.pcm == second.pcm)
        throw std::runtime_error("expected two distinct 7.1.4 blocks");

    for (unsigned epoch = 0; epoch < 2; ++epoch) {
        if (decoder.decode(start).pcm != first.pcm) throw std::runtime_error("DTS start changed");
        observer.reset(epoch, 0);
        const auto observed = observer.decode(eac3, 0, 0);
        if (!observed || observed.frames.size() != 1 || observed.frames.front().regions.empty())
            throw std::runtime_error("missing E-AC-3 observer payload");
        if (decoder.decode(residual).pcm != second.pcm) throw std::runtime_error("lost DTS history");
        decoder.reset();
        const auto continued = observer.decode(eac3, 1, eac3.size());
        if (!continued || continued.frames.size() != 1 ||
            continued.frames.front().scene->data().info.start_sample != 1536)
            throw std::runtime_error("lost E-AC-3 timeline");
    }
}

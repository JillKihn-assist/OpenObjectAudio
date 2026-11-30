// SPDX-License-Identifier: Apache-2.0
// Installed-SDK consumer: an authored IAMF stream decoded by the installed
// IamfReader and rendered by the installed OarRenderer to 5.1 and to two ears.
#include "fixtures/iamf_stream.hpp"

#include <ooa/oar_renderer.hpp>

#include <cmath>
#include <iostream>
#include <stdexcept>

using namespace iamf_fixture;

namespace {

void check(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

constexpr unsigned frame = 480;

Bytes stream() {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(10, 1, {0}));
    append(out, mix_presentation_obu(100, 48000, {{10, 30, 0, 40, {{110, 0, 127}}}}, 32));
    for (unsigned u = 0; u < 3; ++u) {
        append(out, polar_block(40, {{frame, 0, {{110, 0, 127}}}}));
        std::vector<std::int16_t> pcm(frame);
        for (unsigned n = 0; n < frame; ++n) pcm[n] = tone(0, std::int64_t(u) * frame + n);
        append(out, lpcm_frame(0, pcm));
    }
    return out;
}

} // namespace

int main() {
    try {
        ooa::IamfReader reader;
        const auto bytes = stream();
        check(reader.push(bytes) == ooa::IamfStatus::ok, "push");
        const auto end = reader.finish();
        check(end == ooa::IamfStatus::ok || end == ooa::IamfStatus::end_of_stream, "finish");
        std::vector<ooa::IamfFrame> frames;
        while (auto f = reader.pop()) frames.push_back(std::move(*f));
        check(frames.size() == 3 && reader.elements().size() == 1, "frames");
        const auto& plane = frames[1].elements[0].planes[0];
        check(plane.id == ooa::iamf_signal_id(10, 0) && plane.samples[7] == tone(0, frame + 7) / 32768.0f, "element PCM");
        check(frames[0].scene && frames[0].scene->data().elements.size() == 1, "scene binding");

        ooa::OarDiagnostic d;
        auto speakers = ooa::OarRenderer::create({ooa::OarTarget::surround_5_1, 48000, frame}, reader.elements(), d);
        auto ears = ooa::OarRenderer::create({ooa::OarTarget::binaural, 48000, frame}, reader.elements(), d);
        check(speakers && ears && speakers->channels().size() == 6 && ears->channels().size() == 2, "renderers");
        std::vector<double> energy(6), ear(2);
        for (const auto& f : frames) {
            std::vector<std::vector<float>> out;
            check(speakers->render(f, out) == ooa::OarStatus::ok, "render speakers");
            for (std::size_t c = 0; c < 6; ++c)
                for (float v : out[c]) energy[c] += double(v) * v;
            check(ears->render(f, out) == ooa::OarStatus::ok, "render ears");
            for (std::size_t c = 0; c < 2; ++c)
                for (float v : out[c]) {
                    check(std::isfinite(v), "finite binaural output");
                    ear[c] += double(v) * v;
                }
        }
        // A source at +110 degrees: the left surround speaker and the left ear.
        double total = 0;
        for (double e : energy) total += e;
        check(energy[4] > 0.9 * total, "left surround routing");
        check(ear[0] > ear[1], "left ear level");
        std::vector<std::vector<float>> tail;
        check(ears->drain(tail) == ooa::OarStatus::ok && tail[0].size() == ears->tail_samples(), "binaural tail");
    } catch (const std::exception& error) {
        std::cerr << "installed IAMF SDK test failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

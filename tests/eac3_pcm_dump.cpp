// SPDX-License-Identifier: Apache-2.0
// Decode single-programme test streams from the external AC-3 / E-AC-3 encoder.
#include "../src/backends/eac3_decoder.hpp"

#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
const char* label(ooa::SpeakerRole role) {
    using enum ooa::SpeakerRole;
    switch (role) {
    case front_left: return "FL";
    case front_right: return "FR";
    case centre: return "FC";
    case lfe: return "LFE";
    case back_centre: return "BC";
    case surround_left: return "SL";
    case surround_right: return "SR";
    default: throw std::runtime_error("unexpected base speaker");
    }
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 3) throw std::runtime_error("expected input bitstream and output PCM path");
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) throw std::runtime_error("cannot open input");
    const std::vector<std::uint8_t> bytes(std::istreambuf_iterator<char>(input), {});
    std::ofstream pcm(argv[2], std::ios::binary);
    pcm.exceptions(std::ios::failbit | std::ios::badbit);

    ooa::Eac3SyncframeReader reader(bytes);
    ooa::Eac3Decoder decoder;
    std::int64_t sample = 0;
    for (std::uint64_t id = 0; reader.position() < bytes.size(); ++id) {
        const auto start = reader.position();
        for (unsigned blocks = 0; blocks < 6;) {
            const auto next = reader.next();
            if (next.error != ooa::Eac3Error::none)
                throw std::runtime_error("incomplete access unit at byte " + std::to_string(start));
            blocks += next.frame.header.audio_blocks;
        }
        const auto au = std::span(bytes).subspan(start, reader.position() - start);
        const auto decoded = decoder.decode(au, id, start);
        if (!decoded) {
            const auto& d = decoded.diagnostic;
            std::cerr << "AU " << id << " byte " << d.source_byte_offset << " status " << int(d.status)
                      << " stage " << int(d.stage) << " detail " << d.detail << '\n';
            return 1;
        }
        if (decoded.accepted_bytes != au.size()) throw std::runtime_error("partial AU consumption");
        for (const auto& frame : decoded.frames) {
            const auto& data = frame.scene->data();
            if (data.info.start_sample != sample) throw std::runtime_error("discontinuous sample position");
            const auto& bed = std::get<ooa::DirectSpeakers>(data.elements.at(0).content);
            std::cout << data.info.sample_rate << ' ' << data.info.sample_count;
            std::vector<float> interleaved(data.info.sample_count * bed.signals.size());
            for (std::size_t c = 0; c < bed.signals.size(); ++c) {
                std::cout << ' ' << label(bed.layout[c].role);
                const auto& signal = frame.scene->plane(bed.signals[c])->samples;
                for (std::size_t i = 0; i < signal.size(); ++i)
                    interleaved[i * bed.signals.size() + c] = signal[i];
            }
            std::cout << '\n';
            pcm.write(reinterpret_cast<const char*>(interleaved.data()), interleaved.size() * sizeof(float));
            sample += data.info.sample_count;
        }
    }
    pcm.close();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

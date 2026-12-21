// SPDX-License-Identifier: Apache-2.0
// Feed self-authored AC40 frames to the external decoder. Each output
// frame has planar float PCM on stdout and timing records on stderr.
#include <iclforge/ac4/decoder/decoder.hpp>

#include <cstddef>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main(int argc, char** argv) {
    namespace ac4 = iclforge::ac4;
    using namespace std::string_view_literals;
    if ((argc != 2 && argc != 3) || (argv[1] != "core"sv && argv[1] != "full"sv)) return 1;
    if (argc == 3 && argv[2] != "2"sv && argv[2] != "4"sv) return 1;
    const unsigned fraction = argc == 2 ? 1 : argv[2][0] - '0';
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 1;
#endif
    ac4::DecoderConfig config;
    config.decoding = argv[1] == "core"sv ? ac4::DecodingMode::kCore : ac4::DecodingMode::kFull;
    ac4::Decoder decoder(config);
    std::cerr << std::setprecision(17);
    std::size_t start = 0;
    unsigned phase = 0;
    for (;;) {
        unsigned char h[4];
        const auto n = std::fread(h, 1, sizeof(h), stdin);
        if (!n) return phase || std::ferror(stdin) || std::fflush(stdout) || !std::cerr;
        if (n != 4 || h[0] != 0xac || h[1] != 0x40) return 1;
        std::vector<std::byte> raw(h[2] * 256u + h[3]);
        if (std::fread(raw.data(), 1, raw.size(), stdin) != raw.size()) return 1;
        const auto result = decoder.decode(raw);
        // Only the external decoder sees the raw input. Check its delivery
        // cadence without passing any clock or fragment hints to decode().
        phase = (phase + 1) % fraction;
        if (phase && result && !*result) continue;
        if (phase || !result || !*result || (**result).concealed) {
            std::cerr << decoder.refusal_reason() << '\n';
            return 1;
        }
        const auto& frame = **result;
        std::cerr << "F " << frame.sequence_counter << ' ' << frame.sample_rate_hz << ' '
                  << frame.samples << ' ' << decoder.latency_samples() << ' ' << frame.objects.size() << '\n';
        std::size_t channel = 0;
        for (const auto& object : frame.objects) {
            const auto& pcm = object.samples;
            if (pcm.size() != frame.samples ||
                std::fwrite(pcm.data(), sizeof(float), pcm.size(), stdout) != pcm.size()) return 1;
            for (const auto& update : object.updates) {
                const auto& p = update.properties;
                std::cerr << "U " << channel << ' ' << object.lfe << ' ' << start + update.sample
                          << ' ' << update.ramp_samples << ' ' << p.active << ' ' << p.gain_db
                          << ' ' << p.priority << ' ' << p.position[0] << ' ' << p.position[1]
                          << ' ' << p.position[2] << '\n';
            }
            ++channel;
        }
        start += frame.samples;
    }
}

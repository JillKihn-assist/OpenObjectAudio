// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>

#include <array>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string_view>

namespace {
constexpr auto usage = "ooa_truehd_decode input.thd output.s24le\n"
    "Decode aligned 48 kHz TrueHD compatibility audio to interleaved signed 24-bit PCM.\n";

bool decode(std::istream& input, std::FILE* output) {
    ooa::TruehdDecoder decoder;
    std::array<std::uint8_t, 16384> chunk;
    std::array<std::uint8_t, 40 * 6 * 3> packed;
    std::uint64_t frames = 0;
    unsigned channels = 0;
    const auto failed = [](const ooa::TruehdPcmResult& result) {
        std::cerr << "TrueHD AU at byte " << result.byte_offset << ": " << result.error << '\n';
        return false;
    };
    while (input.read(reinterpret_cast<char*>(chunk.data()), chunk.size()) || input.gcount()) {
        auto bytes = std::span(chunk).first(static_cast<std::size_t>(input.gcount()));
        while (!bytes.empty()) {
            const auto result = decoder.push(bytes);
            if (result.status == ooa::TruehdStatus::error) return failed(result);
            bytes = bytes.subspan(result.consumed_bytes);
            if (result.status == ooa::TruehdStatus::need_input) break;
            frames += result.frames;
            channels = result.channels;
            unsigned size = 0;
            for (unsigned i = 0; i < result.frames * channels; ++i) {
                const auto sample = static_cast<std::uint32_t>(result.pcm[i]);
                for (unsigned k = 0; k < 24; k += 8)
                    packed[size++] = static_cast<std::uint8_t>(sample >> k);
            }
            if (std::fwrite(packed.data(), 1, size, output) != size) {
                std::cerr << "PCM write error\n";
                return false;
            }
        }
    }
    if (input.bad()) {
        std::cerr << "FBA read error\n";
        return false;
    }
    const auto end = decoder.finish();
    if (end.status == ooa::TruehdStatus::error) return failed(end);
    std::cout << "48000 Hz, " << channels << " channels, " << frames << " frames\n";
    return true;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    if (argc != 3) {
        std::cerr << usage;
        return 2;
    }
    std::ifstream input(argv[1], std::ios::binary);
    if (!input) {
        std::cerr << "Cannot read input\n";
        return 2;
    }
    auto* output = std::fopen(argv[2], "wbx");
    if (!output) {
        std::cerr << "Cannot create output (expected a new file)\n";
        return 2;
    }
    const bool ok = decode(input, output);
    const bool closed = std::fclose(output) == 0;
    if (!closed) std::cerr << "PCM close error\n";
    if (!ok || !closed) {
        std::remove(argv[2]);
        return 1;
    }
    return 0;
}

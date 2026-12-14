// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>
#include "truehd_slots.hpp"

#include <array>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <numeric>
#include <string_view>

namespace {
constexpr auto usage = "ooa_truehd_decode [--presentation 0|1|2|3] input.thd output.s24le\n"
    "Decode aligned 48 kHz TrueHD audio to interleaved signed 24-bit PCM.\n"
    "0/1/2 select compatibility audio. 3 exports fourth-presentation signals in declared slot order.\n"
    "Four-substream inputs require an explicit selection. 7.1 files use rear before side.\n";

const char* name(ooa::SpeakerRole role) {
    using enum ooa::SpeakerRole;
    switch (role) {
    case front_left: return "FL";
    case front_right: return "FR";
    case centre: return "FC";
    case lfe: return "LFE";
    case side_left:
    case surround_left: return "SL";
    case side_right:
    case surround_right: return "SR";
    case rear_left: return "BL";
    case rear_right: return "BR";
    case top_front_left: return "TFL";
    case top_front_right: return "TFR";
    case top_side_left: return "TSL";
    case top_side_right: return "TSR";
    default: return "?";
    }
}

bool decode(std::istream& input, std::FILE* output, ooa::TruehdPresentation presentation) {
    ooa::TruehdDecoder decoder(presentation);
    std::array<std::uint8_t, 16384> chunk;
    std::array<std::uint8_t, 40 * ooa::TruehdPcmResult::max_channels * 3> packed;
    std::array<unsigned, ooa::TruehdPcmResult::max_channels> order{};
    std::iota(order.begin(), order.end(), 0U);
    std::span<const ooa::SpeakerRole> speakers;
    std::vector<ooa::OamdSlot> slots;
    std::uint64_t frames = 0;
    unsigned index = 0;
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
            if (frames == 0) {
                slots = result.fourth_slots;
                speakers = result.speakers;
                index = result.presentation;
                // Raw 7.1 consumers conventionally read BL/BR before SL/SR.
                if (speakers.size() == 8 && speakers[6] == ooa::SpeakerRole::rear_left)
                    order = {0, 1, 2, 3, 6, 7, 4, 5};
            }
            frames += result.frames;
            unsigned size = 0;
            for (unsigned i = 0; i < result.frames; ++i) {
                for (unsigned j = 0; j < result.channels; ++j) {
                    const auto sample = static_cast<std::uint32_t>(result.pcm[i * result.channels + order[j]]);
                    for (unsigned k = 0; k < 24; k += 8)
                        packed[size++] = static_cast<std::uint8_t>(sample >> k);
                }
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
    std::cout << "48000 Hz, " << (slots.empty() ? speakers.size() : slots.size()) << " channels, " << frames
              << " frames, presentation " << index << ',';
    for (unsigned j = 0; j < speakers.size(); ++j) std::cout << ' ' << name(speakers[order[j]]);
    for (const auto& slot : slots) {
        std::cout << ' ';
        write_truehd_slot(slot);
    }
    std::cout << '\n';
    return true;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    auto presentation = ooa::TruehdPresentation::automatic;
    if (argc == 5 && std::string_view(argv[1]) == "--presentation") {
        const std::string_view value(argv[2]);
        if (value.size() != 1 || value[0] < '0' || value[0] > '3') {
            std::cerr << usage;
            return 2;
        }
        presentation = static_cast<ooa::TruehdPresentation>(value[0] - '0');
    } else if (argc != 3) {
        std::cerr << usage;
        return 2;
    }
    std::ifstream input(argv[argc - 2], std::ios::binary);
    if (!input) {
        std::cerr << "Cannot read input\n";
        return 2;
    }
    const auto* path = argv[argc - 1];
    auto* output = std::fopen(path, "wbx");
    if (!output) {
        std::cerr << "Cannot create output (expected a new file)\n";
        return 2;
    }
    const bool ok = decode(input, output, presentation);
    const bool closed = std::fclose(output) == 0;
    if (!closed) std::cerr << "PCM close error\n";
    if (!ok || !closed) {
        std::remove(path);
        return 1;
    }
    return 0;
}

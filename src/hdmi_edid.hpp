// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "transport/inspect_bursts.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <istream>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace ooa::hdmi {

inline constexpr std::array sad_rates{32000u, 44100u, 48000u, 88200u, 96000u, 176400u, 192000u};

struct ShortAudioDescriptor {
    unsigned block;
    unsigned code;
    unsigned channels;
    unsigned rates;
    unsigned details;

    std::string_view name() const {
        switch (code) {
        case 1: return "lpcm";
        case 2: return "ac3";
        case 7: return "dts";
        case 10: return "eac3";
        case 11: return "dts-hd";
        case 12: return "mat";
        default: return {};
        }
    }
};

struct EdidAudio {
    unsigned extensions{}, cta_blocks{}, displayid_cta_blocks{};
    bool basic_audio{};
    std::optional<bool> dolby_mat_pcm_48_only;
    std::vector<ShortAudioDescriptor> descriptors;

    // CTA describes the programme, not the IEC lane count or link clock.
    // Compare a single SAD at a time: rates and channel limits are paired.
    std::string_view compare(const iec::Inspection& input) const {
        using enum iec::Format;
        unsigned code{};
        switch (input.format) {
        case ac3: code = 2; break;
        case dts_core: code = 7; break;
        case eac3: code = 10; break;
        case dts_hd: code = 11; break;
        case truehd_mat:
            if (dolby_mat_pcm_48_only.value_or(false)) return "mat_pcm_only";
            code = 12;
            break;
        case dts_uhd: return "unknown";
        }
        if (!cta_blocks && !displayid_cta_blocks) return "unknown";
        const auto found = std::ranges::find(sad_rates, input.source_rate_hz);
        std::string_view result = "not_declared";
        for (const auto& sad : descriptors) {
            if (sad.code != code) continue;
            if (!input.source_rate_hz) return "format_only";
            if (found == sad_rates.end() || !(sad.rates & (1u << (found - sad_rates.begin())))) {
                if (result == "not_declared") result = "rate_mismatch";
                continue;
            }
            if (!input.source_channels) return "format_rate";
            if (sad.channels >= input.source_channels) return "format_rate_channels";
            result = "channels_mismatch";
        }
        return result;
    }

    void read_audio_block(unsigned index, std::span<const std::uint8_t> data) {
        if (data.empty() || data.size() % 3) throw std::runtime_error("Invalid CTA audio data block size");
        for (unsigned i = 0; i < data.size(); i += 3) {
            ShortAudioDescriptor sad{index, (data[i] >> 3) & 15u, (data[i] & 7u) + 1,
                                     data[i + 1], data[i + 2]};
            if (sad.name().empty()) continue;
            if ((data[i] & 0x80) || !sad.rates || sad.rates > 127)
                throw std::runtime_error("Invalid CTA short audio descriptor");
            descriptors.push_back(sad);
        }
    }

    void read_vendor_audio(std::span<const std::uint8_t> data) {
        if (data.size() < 3) throw std::runtime_error("Missing CTA vendor audio OUI");
        if (data[0] != 0x46 || data[1] != 0xd0 || data[2] != 0) return;
        if (data.size() < 5) throw std::runtime_error("Truncated Dolby vendor audio block");
        const bool limited = data[4] & 1;
        if (dolby_mat_pcm_48_only && *dolby_mat_pcm_48_only != limited)
            throw std::runtime_error("Conflicting Dolby MAT PCM restrictions");
        dolby_mat_pcm_48_only = limited;
    }

    void read_cta_collection(unsigned index, std::span<const std::uint8_t> blocks, bool top_level) {
        for (std::size_t pos = 0; pos < blocks.size();) {
            const unsigned tag = blocks[pos] >> 5;
            const unsigned size = blocks[pos] & 31;
            if (size > blocks.size() - pos - 1) throw std::runtime_error("Truncated CTA data block");
            const auto data = blocks.subspan(pos + 1, size);
            if (tag == 1) {
                read_audio_block(index, data);
            } else if (tag == 7) {
                if (!size) throw std::runtime_error("Missing CTA extended tag");
                if (data[0] == 0x78) { // HDMI Forum EDID Extension Override Data Block
                    if (!top_level || index != 1 || pos != 0 || extensions != 1 || size != 2 || data[1] < 2)
                        throw std::runtime_error("Invalid HDMI Forum extension count override");
                    extensions = data[1];
                } else if (data[0] == 0x11) {
                    read_vendor_audio(data.subspan(1));
                }
            }
            pos += 1 + size;
        }
    }

    // DisplayID 1.3 Appendix C and 2.0 §4.10. The section checksum covers
    // the four-byte header and payload, excluding the EDID tag and padding.
    void read_displayid(unsigned index, std::span<const std::uint8_t, 128> block) {
        const unsigned size = block[2];
        if (size > 121) throw std::runtime_error("Invalid DisplayID section length");
        const auto section = block.subspan(1, 4 + size + 1);
        if (std::accumulate(section.begin(), section.end(), 0u) % 256)
            throw std::runtime_error("Invalid DisplayID checksum");
        auto blocks = section.subspan(4, size);
        while (!blocks.empty()) {
            // DisplayID filler can end on a partial block header.
            if (blocks.size() < 3 || (!blocks[0] && !blocks[2])) {
                if (std::ranges::any_of(blocks, [](auto byte) { return byte != 0; }))
                    throw std::runtime_error("Invalid DisplayID filler or incomplete block header");
                break;
            }
            if (blocks[2] > blocks.size() - 3) throw std::runtime_error("Truncated DisplayID data block");
            const auto data = blocks.subspan(3, blocks[2]);
            if (blocks[0] == 0x81) {
                ++displayid_cta_blocks;
                read_cta_collection(index, data, false);
            }
            blocks = blocks.subspan(3 + data.size());
        }
    }
};

// E-EDID with CTA-861 revision 3 extensions and DisplayID CTA collections.
// Dolby SAD / VSADB flags follow edid-decode's parse-cta-block.cpp.
inline EdidAudio read_edid(std::istream& input) {
    EdidAudio out;
    std::array<std::uint8_t, 128> block;
    unsigned displayid_version{}, displayid_remaining{};
    for (unsigned index = 0; index <= out.extensions; ++index) {
        if (!input.read(reinterpret_cast<char*>(block.data()), block.size()))
            throw std::runtime_error("Incomplete EDID block");
        if (std::accumulate(block.begin(), block.end(), 0u) % 256)
            throw std::runtime_error("Invalid EDID checksum");
        if (!index) {
            constexpr std::uint8_t header[]{0, 255, 255, 255, 255, 255, 255, 0};
            if (!std::ranges::equal(std::span(block).first<8>(), header) || block[18] != 1)
                throw std::runtime_error("Expected an EDID 1.x base block");
            out.extensions = block[126];
            continue;
        }
        if (block[0] == 0x70) {
            // An omitted continuation could hold a receiver-wide restriction.
            if (displayid_remaining) {
                if (block[1] != displayid_version || block[3] || block[4])
                    throw std::runtime_error("Invalid DisplayID continuation");
                --displayid_remaining;
            } else {
                if (block[1] != 0x13 && block[1] != 0x20 && block[1] != 0x21) continue;
                displayid_version = block[1];
                displayid_remaining = block[4];
            }
            out.read_displayid(index, block);
            continue;
        }
        if (block[0] != 2 || block[1] != 3) continue;
        ++out.cta_blocks;
        out.basic_audio |= (block[3] & 0x40) != 0;
        const unsigned end = block[2];
        if (!end) continue;
        if (end < 4 || end > 127) throw std::runtime_error("Invalid CTA data block collection offset");
        out.read_cta_collection(index, std::span(block).subspan(4, end - 4), true);
    }
    if (displayid_remaining) throw std::runtime_error("Missing DisplayID continuation");
    if (input.peek() != std::istream::traits_type::eof() || input.bad())
        throw std::runtime_error("EDID length disagrees with extension count");
    return out;
}

} // namespace ooa::hdmi

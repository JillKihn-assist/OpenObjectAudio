// SPDX-License-Identifier: Apache-2.0
#include <ooa/ac4_probe.hpp>

#include <ooa/bit_reader.hpp>

#include <array>
#include <limits>

namespace ooa {
namespace {

// ETSI TS 103 190-1, G.4.2. Include the transmitted CRC in the division.
bool valid_crc(std::span<const std::uint8_t> protected_bytes) noexcept {
    std::uint16_t remainder{};
    for (const auto byte : protected_bytes) {
        remainder ^= static_cast<std::uint16_t>(byte << 8);
        for (unsigned bit = 0; bit < 8; ++bit)
            remainder = static_cast<std::uint16_t>((remainder << 1) ^ ((remainder & 0x8000) ? 0x8005 : 0));
    }
    return remainder == 0;
}

// §4.2.2. On continuation the next digit starts after all shorter encodings.
bool variable_bits(BitReader& bits, unsigned width, unsigned bias, unsigned& result) noexcept {
    std::uint64_t value{}, group{};
    while (bits.read(width + 1, group)) {
        value += group >> 1;
        if (value > std::numeric_limits<unsigned>::max() - bias) return false;
        if ((group & 1) == 0) {
            result = static_cast<unsigned>(value) + bias;
            return true;
        }
        value = (value + 1) << width;
    }
    return false;
}

// Tables 83 and 84. Index 13 advances by 2048 base samples at either frequency.
struct Rate { unsigned num, den; };
constexpr std::array<Rate, 14> rates_48k{{
    {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {48000, 1001}, {48, 1},
    {50, 1}, {60000, 1001}, {60, 1}, {100, 1}, {120000, 1001}, {120, 1}, {375, 16}
}};

// TS 103 190-1 §4.2.3.1 and TS 103 190-2 §6.2.1.1 share this prefix.
std::string_view read_toc_prefix(std::span<const std::uint8_t> raw, Ac4Frame& frame) noexcept {
    BitReader bits(raw);
    std::uint64_t version{}, sequence{}, has_wait{}, wait{};
    if (!bits.read(2, version)) return "truncated AC-4 version";
    if (version == 3) return "unsupported AC-4 bitstream version";
    frame.bitstream_version = static_cast<unsigned>(version);
    if (!bits.read(10, sequence) || !bits.read(1, has_wait) ||
        (has_wait && (!bits.read(3, wait) || (wait && !bits.skip(2)))))
        return "truncated AC-4 frame timing";
    if (sequence > 1020) return "invalid AC-4 sequence counter";
    frame.sequence_counter = static_cast<unsigned>(sequence);

    std::uint64_t fs{}, index{}, iframe{}, single{};
    if (!bits.read(1, fs) || !bits.read(4, index) || !bits.read(1, iframe) || !bits.read(1, single))
        return "truncated AC-4 frame information";
    if (index >= rates_48k.size() || (!fs && index != 13))
        return "reserved AC-4 frame rate";
    const Rate rate = fs ? rates_48k[index] : Rate{11025, 512};
    frame.sample_rate = fs ? 48000 : 44100;
    frame.frame_rate_index = static_cast<unsigned>(index);
    frame.frame_rate_num = rate.num;
    frame.frame_rate_den = rate.den;
    frame.iframe_global = iframe != 0;

    if (single) {
        frame.presentations = 1;
    } else {
        std::uint64_t more{};
        if (!bits.read(1, more) || (more && !variable_bits(bits, 2, 2, frame.presentations)))
            return "invalid AC-4 presentation count";
    }
    std::uint64_t has_base{}, base_minus_one{};
    if (!bits.read(1, has_base)) return "truncated AC-4 payload base flag";
    if (has_base) {
        if (!bits.read(5, base_minus_one)) return "truncated AC-4 payload base";
        frame.payload_base = static_cast<unsigned>(base_minus_one + 1);
        if (frame.payload_base == 32 && !variable_bits(bits, 3, 32, frame.payload_base))
            return "invalid AC-4 payload base extension";
    }

    // Even the short config-6 branch needs 5 config/version bits, 2 count
    // bits and a 10-bit emdf_info. The smallest substream index table is
    // 3 bits. Version 2 also carries b_program_id before the presentations.
    const auto minimum = 17ULL * frame.presentations + 3 + (version == 2) + 8ULL * frame.payload_base;
    if (minimum > bits.remaining_bits()) return "AC-4 TOC declarations exceed frame size";
    return {};
}

} // namespace

Ac4Result probe_ac4_frame(std::span<const std::uint8_t> bytes, bool at_end) noexcept {
    const auto incomplete = [at_end](std::size_t required) {
        return at_end ? Ac4Result{Ac4Status::error, 0, 0, "truncated AC-4 sync frame"}
                      : Ac4Result{Ac4Status::need_input, 0, required};
    };
    if (bytes.empty() && at_end) return {Ac4Status::end};
    if ((!bytes.empty() && bytes[0] != 0xac) ||
        (bytes.size() >= 2 && bytes[1] != 0x40 && bytes[1] != 0x41))
        return {Ac4Status::error, 0, 0, "invalid AC-4 sync word"};
    if (bytes.size() < 4) return incomplete(4);

    Ac4Frame frame;
    frame.crc_present = bytes[1] == 0x41;
    std::size_t header = 4;
    frame.raw_frame_bytes = static_cast<std::size_t>((bytes[2] << 8) | bytes[3]);
    if (frame.raw_frame_bytes == 0xffff) {
        header = 7;
        if (bytes.size() < header) return incomplete(header);
        frame.raw_frame_bytes = static_cast<std::size_t>((bytes[4] << 16) | (bytes[5] << 8) | bytes[6]);
    }
    frame.byte_count = header + frame.raw_frame_bytes + (frame.crc_present ? 2 : 0);
    if (bytes.size() < frame.byte_count) return incomplete(frame.byte_count);
    if (frame.crc_present && !valid_crc(bytes.subspan(2, frame.byte_count - 2)))
        return {Ac4Status::error, 0, 0, "AC-4 CRC mismatch"};
    const auto error = read_toc_prefix(bytes.subspan(header, frame.raw_frame_bytes), frame);
    if (!error.empty()) return {Ac4Status::error, 0, 0, error};
    return {Ac4Status::frame_ready, frame.byte_count, 0, {}, frame};
}

} // namespace ooa

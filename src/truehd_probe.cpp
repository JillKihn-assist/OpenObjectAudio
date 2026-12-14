// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_probe.hpp>
#include "oamd_slots.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace ooa {
namespace {
using Bytes = std::span<const std::uint8_t>;
struct Failure { std::string_view reason; };

std::uint16_t word(Bytes bytes, std::size_t offset) {
    if (offset + 2 > bytes.size()) throw Failure{"truncated_header"};
    return static_cast<std::uint16_t>((bytes[offset] << 8) | bytes[offset + 1]);
}

unsigned xor_bytes(Bytes bytes) {
    unsigned value{};
    for (auto byte : bytes) value ^= byte;
    return value;
}

bool check_nibble(unsigned value) {
    return ((value ^ (value >> 4)) & 15) == 15;
}

// Dolby TrueHD high-level bitstream description §§4.2, 4.6–7.
// Direct MSB-first polynomial remainder, including unaligned restart fields.
unsigned remainder(Bytes bytes, unsigned polynomial, unsigned seed = 0,
                   std::size_t begin = 0, std::size_t end = std::dynamic_extent) {
    if (end == std::dynamic_extent) end = bytes.size() * 8;
    const unsigned top = std::bit_floor(polynomial);
    for (auto bit = begin; bit < end; ++bit) {
        seed = (seed << 1) | ((bytes[bit / 8] >> (7 - bit % 8)) & 1U);
        if (seed & top) seed ^= polynomial;
    }
    return seed;
}

void read_fourth(Bytes meaning, std::vector<OamdSlot>& slots) {
    BitReader bits(meaning);
    const auto read = [&](unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw Failure{"short_channel_meaning"};
        return static_cast<unsigned>(value);
    };
    read(4 + 5 + 6); // Extension length, dialogue normalization and mix level.
    const unsigned count = read(5) + 1;
    if (count > 16) throw Failure{"invalid_channel_count"};
    slots.reserve(count);
    unsigned dynamic = 0;
    const OamdBedSlot lfe{0, OamdSpeaker::lfe};
    if (read(1)) {
        const auto has_lfe = read(1);
        if (has_lfe) slots.emplace_back(lfe);
        dynamic = count - has_lfe;
        if (!dynamic) throw Failure{"missing_dynamic_channels"};
    } else {
        const auto types = read(4);
        if (types == 0 || types == 4 || types > 7) throw Failure{"invalid_channel_types"};
        if (types & 1) {
            read(2); // Distribution and reserved bits do not change the slot order.
            if (read(1)) {
                slots.emplace_back(lfe);
            } else {
                read(1);
                const auto mask = read(10);
                if (!mask) throw Failure{"empty_bed"};
                detail::append_standard_bed(slots, 0, mask);
            }
        }
        if (types & 2) {
            const auto format = read(3);
            if (format < 2 || format > 4) throw Failure{"reserved_isf"};
            detail::append_isf(slots, format);
        }
        if (types & 4) dynamic = read(5) + 1;
    }
    if (slots.size() + dynamic != count) throw Failure{"channel_count_mismatch"};
    for (unsigned i = 0; i < dynamic; ++i) slots.emplace_back(OamdDynamicSlot{i});
}

// Tables 13–16. Mask bits are physical substream numbers, not channel counts.
void read_masks(unsigned info, unsigned extension, TruehdPresentations& map) {
    const auto six = (info >> 2) & 3;
    const auto eight = (info >> 4) & 7;
    constexpr unsigned fourth_masks[]{8, 12, 14, 15};
    const unsigned fourth = (info & 128) ? fourth_masks[extension] : 0;
    if (!six || !eight || (six | eight | fourth) >= (1U << map.substreams))
        throw Failure{"invalid_substream_mask"};
    if ((eight == 2 || eight == 3) && eight != six)
        throw Failure{"inconsistent_copy"};
    if (map.substreams == 4) {
        if ((extension == 0 && eight < 4) ||
            (extension == 1 && (eight != 4 || six < 2)) ||
            (extension == 2 && (eight != 6 || six != 2)) ||
            (extension == 3 && (eight != 7 || six != 3)))
            throw Failure{"inconsistent_presentation_masks"};
    }
    map.masks = {1, six, eight, fourth};
}

std::size_t read_major(Bytes au, TruehdPresentations& map) {
    if (au.size() < 32) throw Failure{"short_major"};
    const auto extra_size = (au[29] & 1) ? 2U * (1 + (au[30] >> 4)) : 0U;
    const auto crc_offset = 30 + extra_size;
    const auto stored = word(au, crc_offset);
    if (remainder(au.subspan(4, crc_offset - 4), 0x1002d) != stored)
        throw Failure{"major_crc"};
    if (word(au, 12) != 0xb752) throw Failure{"bad_signature"};
    // Table 3 and §2.2. Both base rates use 40 samples per AU.
    const auto code = au[8] >> 4;
    const auto shift = code & 7;
    if (shift > 2) throw Failure{"reserved_sample_rate"};
    map.sample_rate = ((code & 8) ? 44100U : 48000U) << shift;
    map.samples_per_unit = 40U << shift;
    map.six_channel_assignment = (word(au, 9) >> 7) & 31;
    map.eight_channel_assignment = word(au, 10) & 0x1fff;
    map.standard_layout = !(au[8] & 0x0c);
    map.top_side_assignment = (word(au, 14) & 0x0800) != 0;
    map.evolution = (word(au, 14) & 0x1000) != 0;
    map.mono = (au[9] >> 6) == 3;
    map.substreams = au[20] >> 4;
    if (!map.substreams || map.substreams > 4) throw Failure{"unsupported_substreams"};
    read_masks(au[21], au[20] & 3, map);
    if (map.masks[3]) read_fourth(au.subspan(30, extra_size), map.fourth);
    return crc_offset + 2;
}

unsigned read_restart(Bytes segment, unsigned index, TruehdRestart& restart) {
    const auto marker = word(segment, 0);
    constexpr unsigned expected[]{0xf1ea, 0xf1ea, 0xf1eb, 0xf1ec};
    if (marker != expected[index] && !(index == 1 && marker == 0xf1eb))
        throw Failure{"bad_restart_sync"};
    restart.sync_word = marker & 0x3fff;
    if (segment.size() < 6) throw Failure{"short_restart"};
    // The two block flags precede the restart. ch_assign has max_matrix_chan+1 entries.
    restart.first_channel = segment[4] >> 4;
    restart.last_channel = segment[4] & 15;
    restart.last_matrix_channel = segment[5] >> 4;
    BitReader bits(segment);
    std::uint64_t value;
    restart.dither_shift = segment[5] & 15;
    if (!bits.skip(48) || !bits.read(23, value)) throw Failure{"short_restart"};
    restart.dither_seed = static_cast<unsigned>(value);
    if (!bits.skip(19) || !bits.read(1, value)) throw Failure{"short_restart"};
    restart.error_protect = value != 0;
    if (!bits.read(8, value) || !bits.skip(16)) throw Failure{"short_restart"};
    restart.previous_check = static_cast<unsigned>(value);
    for (unsigned i = 0; i <= restart.last_matrix_channel; ++i) {
        if (!bits.read(6, value)) throw Failure{"short_restart"};
        restart.assignment[i] = static_cast<unsigned>(value);
    }
    const auto end = bits.position();
    if (!bits.read(8, value) || !bits.remaining_bits())
        throw Failure{"short_restart"};
    if (remainder(segment, 0x11d, 0, 2, end) != value) throw Failure{"restart_crc"};
    restart.block_header_bit = static_cast<unsigned>(bits.position());
    return word(segment, 2);
}

Bytes read_extra(Bytes tail) {
    if (tail.empty() || word(tail, 0) == 0) return {};
    const auto words = 1U + (word(tail, 0) & 4095U);
    if (words < 2 || words * 2 != tail.size() || !check_nibble(xor_bytes(tail.first(2))))
        throw Failure{"extra_length"};
    if (xor_bytes(tail.subspan(2)) != 0xa9) throw Failure{"extra_parity"};
    return tail;
}

TruehdUnit inspect(Bytes au, TruehdPresentations& current, std::uint64_t next_sample) {
    TruehdUnit unit;
    unit.byte_count = au.size();
    unit.input_timing = word(au, 2);
    unit.output_sample = next_sample;
    unit.major = word(au, 4) == 0xf872 && word(au, 6) == 0x6fba;
    const bool first = !current.substreams;
    if (first && !unit.major) throw Failure{"requires_fba_major"};
    TruehdPresentations candidate;
    const auto directory = unit.major ? read_major(au, candidate) : 4U;
    if (unit.major && !first && candidate.sample_rate != current.sample_rate)
        throw Failure{"sample_rate_changed"};
    const unsigned count = unit.major ? candidate.substreams : current.substreams;
    auto start = directory;
    std::array<std::uint16_t, 4> entries{};
    for (unsigned i = 0; i < count; ++i) {
        const auto entry = word(au, start);
        entries[i] = entry;
        if (bool(entry & 0x4000) == unit.major) throw Failure{"restart_flag"};
        start += (entry & 0x8000) ? 4 : 2;
    }
    if (start > au.size()) throw Failure{"short_directory"};
    if (!check_nibble(xor_bytes(au.first(4)) ^ xor_bytes(au.subspan(directory, start - directory))))
        throw Failure{"check_nibble"};

    // Each end pointer is relative to the end of the *entire* variable-size directory.
    auto cursor = start;
    for (unsigned i = 0; i < count; ++i) {
        const auto end = start + 2U * (entries[i] & 4095U);
        const auto trailer = (entries[i] & 0x2000) ? 2U : 0U;
        if (end > au.size() || end <= cursor + trailer) throw Failure{"bad_substream_extent"};
        const auto segment = au.subspan(cursor, end - cursor - trailer);
        if (trailer) {
            if ((xor_bytes(segment) ^ 0xa9) != au[end - 2]) throw Failure{"substream_parity"};
            if (remainder(segment, 0x163, 0xa2) != au[end - 1]) throw Failure{"substream_crc"};
        }
        if (unit.major) {
            const auto clock = read_restart(segment, i, unit.restart[i]);
            if (first && !i) unit.output_sample = clock;
            if (clock != (unit.output_sample & 0xffff)) throw Failure{"discontinuous_output_timing"};
        }
        unit.segments[i] = segment;
        cursor = end;
    }
    unit.extra_data = read_extra(au.subspan(cursor));
    if (unit.major) current = std::move(candidate);
    return unit;
}
} // namespace

TruehdMetadataResult read_truehd_metadata(
    const TruehdPresentations& map, const TruehdUnit& unit, OamdDecoder& decoder) {
    const auto extra = unit.extra_data;
    if (!map.evolution || extra.empty()) return {};
    // EXTRA_DATA header, reserved nibble + byte count, body, padding, parity.
    if (extra.size() < 5) return {"short_evolution"};
    const auto length = word(extra, 2) & 0xfffU;
    const auto data = extra.subspan(4, extra.size() - 5);
    if (length > data.size()) return {"bad_evolution_length"};
    if (std::ranges::any_of(data.subspan(length), [](auto byte) { return byte != 0; }))
        return {"nonzero_evolution_padding"};
    if (!length) return {};
    const auto parsed = parse_truehd_evolution(data.first(length));
    if (parsed.error != EmdfError::none) return {"invalid_evolution"};
    const auto& container = parsed.container;
    const EmdfPayload* selected = nullptr;
    for (const auto& payload : container.payloads) {
        if (payload.id != 11) continue;
        if (selected) return {"ambiguous_oamd"};
        selected = &payload;
    }
    if (!selected) return {};
    if (!map.masks[3]) return {"missing_fourth_presentation"};
    auto decoded = decoder.decode(selected->data);
    if (decoded.error != OamdError::none) return {"invalid_embedded_oamd"};
    for (const auto& diagnostic : decoded.frame.issues) {
        if (diagnostic.issue == OamdIssue::unverified_nonstandard_order ||
            diagnostic.issue == OamdIssue::reserved_program_category) return {"unverified_oamd_slots"};
    }
    if (decoded.frame.program.slots != map.fourth) return {"oamd_slot_mismatch"};
    return {{}, TruehdOamd{std::move(decoded.frame), selected->config, container.key_id,
                          container.protection.primary_code, container.protection.secondary_code}};
}

TruehdResult TruehdProbe::push(Bytes bytes) {
    if (!error_.empty()) return {TruehdStatus::error, 0, offset_, error_};
    if (closed_) return {TruehdStatus::error, 0, offset_, "closed"};
    TruehdResult result{TruehdStatus::need_input, 0, offset_};
    const auto take = [&](std::size_t total) {
        const auto n = std::min(bytes.size(), total - buffered_);
        std::copy_n(bytes.begin(), n, buffer_.begin() + buffered_);
        bytes = bytes.subspan(n);
        result.consumed_bytes += n;
        buffered_ += n;
        return buffered_ == total;
    };
    if (buffered_ < 2 && !take(2)) return result;
    const auto length = 2U * (word(buffer_, 0) & 4095U);
    try {
        if (length < 8) throw Failure{"invalid_length"};
        if (!take(length)) return result;
        result.unit = inspect(Bytes(buffer_).first(length), presentations_, next_sample_);
        result.status = TruehdStatus::unit_ready;
        buffered_ = 0;
        offset_ += length;
        next_sample_ = result.unit.output_sample + presentations_.samples_per_unit;
    } catch (const Failure& failure) {
        error_ = failure.reason;
        result.status = TruehdStatus::error;
        result.error = error_;
    }
    return result;
}

TruehdResult TruehdProbe::finish() noexcept {
    closed_ = true;
    if (error_.empty() && buffered_) error_ = "truncated_unit";
    if (error_.empty() && !offset_) error_ = "empty_stream";
    return {error_.empty() ? TruehdStatus::end : TruehdStatus::error, 0, offset_, error_};
}

void TruehdProbe::reset() noexcept {
    *this = {};
}

} // namespace ooa

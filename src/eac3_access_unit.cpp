#include <ooa/eac3_access_unit.hpp>

#include <array>

namespace ooa {

Eac3HeaderResult parse_eac3_syncframe_header(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.size() < 6)
        return {Eac3Error::truncated_header, {}};

    Eac3ByteOrder order{};
    if (bytes[0] == 0x0b && bytes[1] == 0x77)
        order = Eac3ByteOrder::big_endian;
    else if (bytes[0] == 0x77 && bytes[1] == 0x0b)
        order = Eac3ByteOrder::word_swapped;
    else
        return {Eac3Error::invalid_syncword, {}};

    const auto byte = [&](std::size_t index) {
        return bytes[order == Eac3ByteOrder::word_swapped ? index ^ 1U : index];
    };
    constexpr std::array<std::uint32_t, 3> rates{48000, 44100, 32000};
    Eac3SyncframeHeader header{};
    header.byte_order = order;
    header.bitstream_id = byte(5) >> 3;
    const unsigned rate_code = byte(4) >> 6;
    if (header.bitstream_id <= 10) {
        // TS 102 366 Tables 4.1 and 4.13. At 44.1 kHz the low bit selects
        // the shorter or longer integer word count for the same bitrate.
        constexpr std::array<unsigned, 19> kbps{
            32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 576, 640};
        const unsigned size_code = byte(4) & 63;
        if (rate_code == 3)
            return {Eac3Error::reserved_sample_rate, {}};
        if (size_code >= kbps.size() * 2)
            return {Eac3Error::invalid_frame_size, {}};
        if (bytes.size() < (order == Eac3ByteOrder::word_swapped ? 8U : 7U))
            return {Eac3Error::truncated_header, {}};
        const unsigned bitrate = kbps[size_code / 2];
        const unsigned words = bitrate * (1536 * 1000 / 16) / rates[rate_code]
                             + (rate_code == 1 ? size_code % 2 : 0);
        header.frame_bytes = static_cast<std::uint16_t>(words * 2);
        const auto shift = header.bitstream_id > 8 ? header.bitstream_id - 8 : 0;
        header.sample_rate_hz = rates[rate_code] >> shift;
        header.audio_blocks = 6;
        header.stream_type = Eac3StreamType::ac3_core;
        // The conditional cmixlev, surmixlev and dsurmod fields precede lfeon.
        const auto mode = header.audio_coding_mode = byte(6) >> 5;
        unsigned lfe_mask = 0x10;
        if ((mode & 1U) && mode != 1) lfe_mask >>= 2;
        if ((mode & 4U) || mode == 2) lfe_mask >>= 2;
        header.lfe_on = (byte(6) & lfe_mask) != 0;
        return {Eac3Error::none, header};
    }

    if (header.bitstream_id > 16)
        return {Eac3Error::unsupported_bitstream_id, {}};
    const unsigned stream_type = byte(2) >> 6;
    if (stream_type == 3)
        return {Eac3Error::reserved_stream_type, {}};
    header.stream_type = static_cast<Eac3StreamType>(stream_type);
    header.substream_id = (byte(2) >> 3) & 7;
    header.frame_bytes = static_cast<std::uint16_t>((((byte(2) & 7) << 8) + byte(3) + 1) * 2);
    if (header.frame_bytes < 8) // Six-byte prefix and trailing CRC.
        return {Eac3Error::invalid_frame_size, {}};
    header.audio_coding_mode = (byte(4) >> 1) & 7;
    header.lfe_on = (byte(4) & 1) != 0;
    const unsigned blocks_or_rate2 = (byte(4) >> 4) & 3;
    constexpr std::array<std::uint8_t, 4> blocks{1, 2, 3, 6};
    if (rate_code == 3) {
        // ETSI TS 102 366 V1.2.1 E.1.3.1.5 reduced-rate syntax.
        if (blocks_or_rate2 == 3)
            return {Eac3Error::reserved_sample_rate, {}};
        header.sample_rate_hz = rates[blocks_or_rate2] / 2;
        header.audio_blocks = 6;
    } else {
        header.sample_rate_hz = rates[rate_code];
        header.audio_blocks = blocks[blocks_or_rate2];
    }
    return {Eac3Error::none, header};
}

Eac3SyncframeReader::Eac3SyncframeReader(std::span<const std::uint8_t> bytes) noexcept
    : bytes_(bytes) {}

Eac3SyncframeResult Eac3SyncframeReader::next() noexcept {
    if (position_ == bytes_.size())
        return {Eac3Error::end_of_input, position_, {}};
    const auto remaining = bytes_.subspan(position_);
    const auto parsed = parse_eac3_syncframe_header(remaining);
    if (parsed.error != Eac3Error::none)
        return {parsed.error, position_, {}};
    if (remaining.size() < parsed.header.frame_bytes)
        return {Eac3Error::truncated_frame, position_, {}};
    const Eac3SyncframeResult result{
        Eac3Error::none, position_, {parsed.header, remaining.first(parsed.header.frame_bytes)}};
    position_ += parsed.header.frame_bytes;
    return result;
}

std::size_t Eac3SyncframeReader::position() const noexcept { return position_; }

namespace {

bool same_configuration(const Eac3SyncframeHeader& a, const Eac3SyncframeHeader& b) noexcept {
    return a.stream_type == b.stream_type && a.substream_id == b.substream_id
        && a.bitstream_id == b.bitstream_id && a.audio_coding_mode == b.audio_coding_mode
        && a.lfe_on == b.lfe_on && a.sample_rate_hz == b.sample_rate_hz;
}

} // namespace

Eac3AccessUnitResult inspect_eac3_access_unit(std::span<const std::uint8_t> sample) noexcept {
    // Up to eight independent substreams, each with eight dependents (E.1.3.1.2).
    std::array<Eac3SyncframeHeader, 8 * 9> configuration{};
    std::size_t expected_frames_per_group = 0;
    std::size_t group_position = 0;
    bool configuration_established = false;
    bool have_primary = false;
    unsigned next_independent_id = 0;
    unsigned next_dependent_id = 0;
    unsigned group_blocks = 0;
    unsigned total_blocks = 0;
    Eac3StreamType current_independent_type{};
    Eac3AccessUnitInfo info{};
    Eac3SyncframeReader reader(sample);

    const auto finish_group = [&] {
        if (!configuration_established) {
            expected_frames_per_group = group_position;
            configuration_established = true;
        }
        return group_position == expected_frames_per_group;
    };
    for (;;) {
        const auto parsed = reader.next();
        if (parsed.error == Eac3Error::end_of_input)
            break;
        if (parsed.error != Eac3Error::none)
            return {parsed.error, parsed.byte_offset, {}};
        const auto& header = parsed.frame.header;
        const bool independent = header.stream_type != Eac3StreamType::dependent;
        if (independent && header.substream_id == 0) {
            if (have_primary && !finish_group())
                return {Eac3Error::inconsistent_substream_configuration, parsed.byte_offset, {}};
            if (!have_primary)
                info.sample_rate_hz = header.sample_rate_hz;
            have_primary = true;
            ++info.time_groups;
            group_blocks = header.audio_blocks;
            total_blocks += group_blocks;
            if (total_blocks > 6)
                return {Eac3Error::invalid_block_count, parsed.byte_offset, {}};
            group_position = 0;
            next_independent_id = 0;
            next_dependent_id = 0;
        }
        if (!have_primary)
            return {Eac3Error::invalid_substream_order, parsed.byte_offset, {}};
        if (header.sample_rate_hz != info.sample_rate_hz)
            return {Eac3Error::inconsistent_substream_configuration, parsed.byte_offset, {}};
        if (header.audio_blocks != group_blocks)
            return {Eac3Error::invalid_block_count, parsed.byte_offset, {}};

        if (independent) {
            if (header.substream_id != next_independent_id)
                return {Eac3Error::invalid_substream_order, parsed.byte_offset, {}};
            ++next_independent_id;
            next_dependent_id = 0;
            current_independent_type = header.stream_type;
        } else {
            if (current_independent_type == Eac3StreamType::converted_from_ac3
                || header.substream_id != next_dependent_id)
                return {Eac3Error::invalid_substream_order, parsed.byte_offset, {}};
            ++next_dependent_id;
        }
        if (configuration_established) {
            if (group_position >= expected_frames_per_group
                || !same_configuration(header, configuration[group_position]))
                return {Eac3Error::inconsistent_substream_configuration, parsed.byte_offset, {}};
        } else {
            // Sequential three-bit IDs above bound the first group to 72 frames.
            configuration[group_position] = header;
            if (independent) {
                ++info.independent_substreams;
                info.programmes[header.substream_id].stream_type = header.stream_type;
            } else {
                ++info.dependent_substreams;
                ++info.programmes[next_independent_id - 1].dependent_substreams;
            }
        }
        ++group_position;
        ++info.syncframe_count;
    }
    if (!have_primary)
        return {Eac3Error::invalid_block_count, reader.position(), {}};
    if (!finish_group())
        return {Eac3Error::inconsistent_substream_configuration, reader.position(), {}};
    if (total_blocks != 6)
        return {Eac3Error::invalid_block_count, reader.position(), {}};
    info.samples_per_substream = 1536;
    return {Eac3Error::none, 0, info};
}

} // namespace ooa

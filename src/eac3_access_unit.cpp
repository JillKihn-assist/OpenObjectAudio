#include <ooa/eac3_access_unit.hpp>
#include <ooa/bit_reader.hpp>

#include <array>

namespace ooa {

Eac3HeaderResult parse_eac3_syncframe_header(std::span<const std::uint8_t> bytes) noexcept {
    constexpr std::size_t prefix_bytes = 6;
    if (bytes.size() < prefix_bytes)
        return {Eac3Error::truncated_header, {}};

    Eac3ByteOrder order{};
    if (bytes[0] == 0x0b && bytes[1] == 0x77)
        order = Eac3ByteOrder::big_endian;
    else if (bytes[0] == 0x77 && bytes[1] == 0x0b)
        order = Eac3ByteOrder::word_swapped;
    else
        return {Eac3Error::invalid_syncword, {}};

    std::array<std::uint8_t, prefix_bytes> prefix{};
    for (std::size_t i = 0; i < prefix.size(); ++i)
        prefix[i] = bytes[order == Eac3ByteOrder::word_swapped ? i ^ 1U : i];
    BitReader bits(prefix);
    const auto field = [&bits](unsigned count) {
        std::uint64_t value = 0;
        // The six-byte prefix contains all 45 bits read below.
        (void) bits.read(count, value);
        return value;
    };
    (void) field(16);
    const auto stream_type = field(2);
    Eac3SyncframeHeader header{};
    header.byte_order = order;
    header.substream_id = static_cast<std::uint8_t>(field(3));
    header.frame_bytes = static_cast<std::uint16_t>((field(11) + 1) * 2);
    const auto rate_code = field(2);
    const auto blocks_or_rate2 = field(2);
    header.audio_coding_mode = static_cast<std::uint8_t>(field(3));
    header.lfe_on = field(1) != 0;
    header.bitstream_id = static_cast<std::uint8_t>(field(5));

    // AC-3 also places bsid at bit 40; classify before interpreting other fields.
    if (header.bitstream_id < 11 || header.bitstream_id > 16)
        return {Eac3Error::unsupported_bitstream_id, {}};
    if (stream_type == 3)
        return {Eac3Error::reserved_stream_type, {}};
    header.stream_type = static_cast<Eac3StreamType>(stream_type);
    // A frame must at least contain this prefix and the trailing 16-bit CRC.
    if (header.frame_bytes < prefix_bytes + 2)
        return {Eac3Error::invalid_frame_size, {}};

    constexpr std::array<std::uint32_t, 3> rates{48000, 44100, 32000};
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
            if (current_independent_type != Eac3StreamType::independent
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
            if (independent)
                ++info.independent_substreams;
            else
                ++info.dependent_substreams;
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

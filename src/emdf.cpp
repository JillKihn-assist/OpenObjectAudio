#include <ooa/emdf.hpp>

#include <array>
#include <limits>
#include <utility>

namespace ooa {
namespace {

constexpr unsigned sync_field_bits = 16;
constexpr unsigned sync_header_bits = 2 * sync_field_bits;
constexpr unsigned emdf_syncword = 0x5838;
constexpr std::array<std::size_t, 4> protection_bits{0, 8, 32, 128};

class ContainerParser {
public:
    ContainerParser(std::span<const std::uint8_t> bytes, BitReader reader) noexcept
        : bytes_(bytes), bits_(reader) {}

    bool parse(EmdfContainer& container, bool evolution = false) {
        if (!read_extended(2, container.version))
            return false;
        if (container.version != 0)
            return fail(EmdfError::unsupported_version);
        if (!read_extended(3, container.key_id))
            return false;

        // H.2.1.2.0 places config and size inside the loop for nonzero IDs.
        for (;;) {
            EmdfPayload payload;
            if (!read_extended(5, payload.id))
                return false;
            if (payload.id == 0)
                break;
            if (!read_config(payload.config, evolution) || !read_payload(payload.data))
                return false;
            container.payloads.push_back(payload);
        }
        return read_protection(container.protection, evolution) &&
               read_padding(container.padding_bits, evolution);
    }

    EmdfError error() const noexcept { return error_; }
    std::size_t position() const noexcept { return bits_.position(); }

private:
    bool fail(EmdfError error) noexcept {
        error_ = error;
        return false;
    }

    template <typename T>
    bool read(unsigned width, T& value) noexcept {
        std::uint64_t raw{};
        if (!bits_.read(width, raw))
            return fail(EmdfError::truncated_syntax);
        value = static_cast<T>(raw);
        return true;
    }

    template <typename T>
    bool read_optional(unsigned width, std::optional<T>& value) noexcept {
        bool present{};
        if (!read(1, present))
            return false;
        if (present) {
            T raw{};
            if (!read(width, raw))
                return false;
            value = raw;
        }
        return true;
    }

    bool read_variable(unsigned width, std::uint64_t& value, unsigned max_groups = 0) noexcept {
        value = 0;
        for (unsigned group_index = 1;; ++group_index) {
            std::uint64_t group{};
            if (!read(width + 1, group))
                return false;
            value += group >> 1;
            if ((group & 1) == 0)
                return true;
            if (max_groups == group_index)
                return fail(EmdfError::invalid_duration);

            // H.2.1.2.1 multiplies (value + 1) by 2^width on continuation.
            // This leaves width clear low bits for the next group's addition.
            if (value >= (std::numeric_limits<std::uint64_t>::max() >> width))
                return fail(EmdfError::field_overflow);
            value = (value + 1) << width;
        }
    }

    bool read_optional_variable(
        unsigned width, std::optional<std::uint64_t>& value, unsigned max_groups = 0) noexcept {
        bool present{};
        if (!read(1, present))
            return false;
        if (present) {
            std::uint64_t raw{};
            if (!read_variable(width, raw, max_groups))
                return false;
            value = raw;
        }
        return true;
    }

    bool read_extended(unsigned width, std::uint64_t& value) noexcept {
        if (!read(width, value))
            return false;
        if (value == (std::uint64_t{1} << width) - 1) {
            std::uint64_t extended{};
            if (!read_variable(width, extended))
                return false;
            if (extended > std::numeric_limits<std::uint64_t>::max() - value)
                return fail(EmdfError::field_overflow);
            value += extended;
        }
        return true;
    }

    bool read_config(EmdfPayloadConfig& config, bool evolution) noexcept {
        if (!read_optional(11, config.sample_offset))
            return false;
        if (config.sample_offset && !read(1, config.reserved_after_sample_offset))
            return false;
        // Evolution uses this bit to continue beyond the supported 11-bit
        // offset. EMDF reserves it and retains its value for inspection.
        if (evolution && config.reserved_after_sample_offset)
            return fail(EmdfError::field_overflow);
        if (!read_optional_variable(11, config.duration, 2) ||
            !read_optional_variable(2, config.group_id) ||
            !read_optional(8, config.codec_data) ||
            !read(1, config.discard_unknown))
            return false;
        if (config.discard_unknown)
            return true;
        if (!config.sample_offset) {
            bool frame_aligned{};
            if (!read(1, frame_aligned))
                return false;
            config.frame_aligned = frame_aligned;
            if (frame_aligned && (!read(1, config.create_duplicate) ||
                                  !read(1, config.remove_duplicate)))
                return false;
        }
        if (config.sample_offset || config.frame_aligned.value_or(false)) {
            std::uint8_t priority{};
            std::uint8_t proc_allowed{};
            if (!read(5, priority) || !read(2, proc_allowed))
                return false;
            config.priority = priority;
            config.proc_allowed = proc_allowed;
        }
        return true;
    }

    bool read_range(std::size_t bit_count, BitRange& range) noexcept {
        const auto start_bit = bits_.position();
        if (!bits_.skip(bit_count))
            return fail(EmdfError::truncated_syntax);
        range = {bytes_, start_bit, bit_count};
        return true;
    }

    bool read_payload(BitRange& data) noexcept {
        std::uint64_t size_bytes{};
        if (!read_variable(8, size_bytes))
            return false;
        if (size_bytes > bits_.remaining_bits() / 8)
            return fail(EmdfError::truncated_syntax);
        return read_range(static_cast<std::size_t>(size_bytes) * 8, data);
    }

    bool read_protection(EmdfProtection& protection, bool evolution) noexcept {
        if (!read(2, protection.primary_code) || !read(2, protection.secondary_code))
            return false;
        if (!evolution && protection.primary_code == 0)
            return fail(EmdfError::invalid_protection_length);
        return read_range(protection_bits[protection.primary_code], protection.primary) &&
               read_range(protection_bits[protection.secondary_code], protection.secondary);
    }

    bool read_padding(std::uint8_t& count, bool evolution) noexcept {
        // TrueHD may count the pad up to EXTRA_DATA parity in the body.
        // The 16-bit Evolution header + body + 8-bit parity fill whole words
        // only when the declared body has an odd number of bytes.
        const bool word_aligned = evolution && bytes_.size() % 2 == 1;
        const auto remaining = bits_.remaining_bits();
        if (remaining >= (word_aligned ? 16U : 8U))
            return fail(EmdfError::invalid_padding);

        std::uint16_t value{};
        if (!read(static_cast<unsigned>(remaining), value))
            return false;
        if (value != 0)
            return fail(EmdfError::invalid_padding);
        count = static_cast<std::uint8_t>(remaining);
        return true;
    }

    std::span<const std::uint8_t> bytes_;
    BitReader bits_;
    EmdfError error_{};
};

} // namespace

EmdfParseResult parse_truehd_evolution(std::span<const std::uint8_t> body) {
    if (body.size() > 4095) return {.error = EmdfError::invalid_range};
    EmdfContainer container{.body_bytes = static_cast<std::uint16_t>(body.size())};
    ContainerParser parser(body, BitReader(body));
    if (!parser.parse(container, true))
        return {.error = parser.error(), .error_bit = parser.position()};
    return {.consumed_bits = parser.position(), .next_bit = parser.position(),
            .container = std::move(container)};
}

EmdfParseResult parse_emdf(
    std::span<const std::uint8_t> bytes, std::size_t start_bit, std::size_t bit_count) {
    const auto failure = [start_bit](EmdfError error, std::size_t error_bit) {
        return EmdfParseResult{.error = error, .next_bit = start_bit, .error_bit = error_bit};
    };

    auto bits = BitReader::from_range({bytes, start_bit, bit_count});
    if (!bits)
        return failure(EmdfError::invalid_range, start_bit);
    std::uint64_t syncword{};
    if (!bits->read(sync_field_bits, syncword))
        return failure(EmdfError::truncated_sync, bits->position());
    if (syncword != emdf_syncword)
        return failure(EmdfError::invalid_syncword, start_bit);
    std::uint64_t body_bytes{};
    if (!bits->read(sync_field_bits, body_bytes))
        return failure(EmdfError::truncated_sync, bits->position());
    const auto body_bits = static_cast<std::size_t>(body_bytes) * 8;
    if (!bits->limit(body_bits))
        return failure(EmdfError::truncated_container, bits->position() + bits->remaining_bits());

    EmdfContainer container{.body_bytes = static_cast<std::uint16_t>(body_bytes)};
    ContainerParser parser(bytes, *bits);
    if (!parser.parse(container))
        return failure(parser.error(), parser.position());
    return {
        .consumed_bits = sync_header_bits + body_bits,
        .next_bit = parser.position(),
        .container = std::move(container),
    };
}

} // namespace ooa

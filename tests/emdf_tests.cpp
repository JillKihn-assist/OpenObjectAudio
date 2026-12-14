#include <ooa/emdf.hpp>

#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool condition, const char* expression, int line) {
    if (!condition)
        throw std::runtime_error(std::string("line ") + std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __LINE__)

using ooa::EmdfError;

struct BitWriter {
    std::vector<std::uint8_t> bytes;
    std::size_t size{};

    void put(std::uint64_t value, unsigned width) {
        for (unsigned bit = width; bit != 0; --bit, ++size) {
            if (size % 8 == 0)
                bytes.push_back(0);
            if ((value >> (bit - 1)) & 1)
                bytes.back() |= static_cast<std::uint8_t>(0x80U >> (size % 8));
        }
    }

    void variable(std::uint64_t value, unsigned width) {
        // Annex H Table H.2.1: subtract the ranges for shorter encodings.
        std::uint64_t group_range = std::uint64_t{1} << width;
        const auto mask = group_range - 1;
        unsigned groups = 1;
        while (value >= group_range) {
            value -= group_range;
            ++groups;
            if (group_range > (std::numeric_limits<std::uint64_t>::max() >> width))
                break;
            group_range <<= width;
        }
        for (unsigned group = groups; group != 0; --group) {
            const auto shift = (group - 1) * width;
            put((value >> shift) & mask, width);
            put(group != 1, 1);
        }
    }

    void extended(std::uint64_t value, unsigned width) {
        const auto escape = (std::uint64_t{1} << width) - 1;
        if (value < escape) {
            put(value, width);
        } else {
            put(escape, width);
            variable(value - escape, width);
        }
    }

    void append(const BitWriter& other) {
        for (std::size_t bit = 0; bit < other.size; ++bit)
            put((other.bytes[bit / 8] & (0x80U >> (bit % 8))) != 0, 1);
    }
};

constexpr std::array<unsigned, 4> protection_sizes{0, 8, 32, 128};

std::uint8_t protection_byte(unsigned code, unsigned index) {
    return static_cast<std::uint8_t>(0xa9U ^ (code << 4) ^ (index * 37));
}

void finish_body(BitWriter& body, unsigned primary, unsigned secondary) {
    body.put(0, 5); // Terminator.
    body.put(primary, 2);
    body.put(secondary, 2);
    for (const auto code : {primary, secondary})
        for (unsigned i = 0; i < protection_sizes[code] / 8; ++i)
            body.put(protection_byte(code, i), 8);
}

void write_container(BitWriter& stream, const BitWriter& body, std::size_t declared_bytes) {
    stream.put(0x5838, 16);
    stream.put(declared_bytes, 16);
    stream.append(body);
    stream.put(0, static_cast<unsigned>((8 - body.size % 8) % 8));
}

BitWriter make_container(const BitWriter& body) {
    BitWriter stream;
    write_container(stream, body, body.bytes.size());
    return stream;
}

BitWriter minimal_body(unsigned primary = 1, unsigned secondary = 0) {
    BitWriter body;
    body.put(0, 5); // Version and key.
    finish_body(body, primary, secondary);
    return body;
}

std::uint8_t fixture_byte(std::size_t index) {
    return static_cast<std::uint8_t>((index * 31) ^ (index / 4));
}

BitWriter detailed_body() {
    BitWriter body;
    body.put(0, 2);
    body.extended(80, 3);

    body.put(11, 5);
    body.put(1, 1); // Sample offset exists.
    body.put(1901, 11);
    body.put(1, 1); // Reserved bit.
    body.put(1, 1); // Duration exists.
    body.variable(4196351, 11);
    body.put(1, 1); // Group ID exists.
    body.variable(21, 2);
    body.put(1, 1); // Codec data exists.
    body.put(0xa5, 8);
    body.put(0, 1); // Retain unknown.
    body.put(31, 5); // Priority.
    body.put(2, 2); // Processing allowed.
    body.variable(260, 8);
    for (std::size_t i = 0; i < 260; ++i)
        body.put(fixture_byte(i), 8);

    body.put(14, 5);
    body.put(0, 2); // No sample offset or duration.
    body.put(1, 1);
    body.variable(21, 2);
    body.put(0, 2); // No codec data, retain unknown.
    body.put(0b110, 3); // Frame aligned, create duplicate, preserve duplicates.
    body.put(0, 5);
    body.put(3, 2);
    body.variable(2, 8);
    body.put(0x5838, 16);

    body.extended(1100, 5);
    body.put(0, 3); // No sample offset, duration or group.
    body.put(1, 1);
    body.put(0, 8); // Present, with value zero.
    body.put(1, 1); // Discard unknown on transcode.
    body.variable(1, 8);
    body.put(0x36, 8);

    body.extended(31, 5);
    body.put(0, 6); // No optional data, retain unknown, explicitly not frame aligned.
    body.variable(0, 8);

    finish_body(body, 3, 2);
    return body;
}

void check_protection(const ooa::BitRange& range, unsigned code) {
    CHECK(range.bit_count == protection_sizes[code]);
    auto bits = ooa::BitReader::from_range(range);
    CHECK(bits);
    std::uint64_t value{};
    for (unsigned i = 0; i < protection_sizes[code] / 8; ++i)
        CHECK(bits->read(8, value) && value == protection_byte(code, i));
    CHECK(bits->remaining_bits() == 0);
    value = 42;
    CHECK(!bits->read(1, value));
    CHECK(value == 42 && bits->position() == range.start_bit + range.bit_count);
}

void bit_range_tests() {
    const std::array<std::uint8_t, 3> bytes{0x31, 0x70, 0xff};
    auto bits = ooa::BitReader::from_range({bytes, 3, 10});
    CHECK(bits && bits->position() == 3 && bits->remaining_bits() == 10);
    CHECK(!bits->limit(11));
    CHECK(bits->position() == 3 && bits->remaining_bits() == 10);
    std::uint64_t value = 250;
    CHECK(!bits->read(11, value));
    CHECK(value == 250 && bits->position() == 3);
    CHECK(!bits->skip(11) && bits->position() == 3);
    CHECK(bits->align_to_byte() && bits->position() == 8);
    CHECK(bits->limit(3) && bits->remaining_bits() == 3);
    CHECK(bits->read(3, value) && value == 3);
    CHECK(!bits->align_to_byte() && bits->position() == 11);
    CHECK(!ooa::BitReader::from_range({bytes, 25, 0}));
    CHECK(!ooa::BitReader::from_range({bytes, 1, std::numeric_limits<std::size_t>::max()}));
    CHECK(ooa::BitReader::from_range({bytes, 24, 0}));
}

void container_tests() {
    const auto detailed = detailed_body();
    const auto minimal = minimal_body();
    for (unsigned offset = 0; offset < 8; ++offset) {
        BitWriter stream;
        stream.put(0x7f, offset);
        write_container(stream, detailed, detailed.bytes.size());
        write_container(stream, minimal, minimal.bytes.size());
        stream.put(0x1f, 5);
        const auto result = ooa::parse_emdf(stream.bytes, offset, stream.size - offset);
        CHECK(result.error == EmdfError::none);
        CHECK(result.consumed_bits == 2520 && result.next_bit == offset + 2520);
        const auto& parsed = result.container;
        CHECK(parsed.body_bytes == 311 && parsed.version == 0 && parsed.key_id == 80);
        CHECK(parsed.padding_bits == 1 && parsed.payloads.size() == 4);

        const auto& timed = parsed.payloads[0];
        CHECK(timed.id == 11 && timed.config.group_id == 21);
        CHECK(timed.config.sample_offset == 1901 && timed.config.reserved_after_sample_offset);
        CHECK(timed.config.duration == 4196351 && timed.config.codec_data == 0xa5);
        CHECK(!timed.config.discard_unknown && !timed.config.frame_aligned);
        CHECK(!timed.config.create_duplicate && !timed.config.remove_duplicate);
        CHECK(timed.config.priority == 31 && timed.config.proc_allowed == 2);
        CHECK(timed.data.bytes.data() == stream.bytes.data());
        CHECK(timed.data.start_bit == offset + 137 && timed.data.bit_count == 2080);
        auto payload_bits = ooa::BitReader::from_range(timed.data);
        CHECK(payload_bits);
        std::uint64_t byte{};
        for (std::size_t i = 0; i < 260; ++i)
            CHECK(payload_bits->read(8, byte) && byte == fixture_byte(i));
        CHECK(!payload_bits->read(1, byte));

        const auto& aligned = parsed.payloads[1];
        CHECK(aligned.id == 14 && aligned.config.group_id == 21);
        CHECK(!aligned.config.sample_offset && !aligned.config.duration && !aligned.config.codec_data);
        CHECK(aligned.config.frame_aligned == true);
        CHECK(aligned.config.create_duplicate && !aligned.config.remove_duplicate);
        CHECK(aligned.config.priority == 0 && aligned.config.proc_allowed == 3);
        CHECK(aligned.data.start_bit == offset + 2255 && aligned.data.bit_count == 16);
        auto aligned_bits = ooa::BitReader::from_range(aligned.data);
        CHECK(aligned_bits && aligned_bits->read(16, byte) && byte == 0x5838);

        const auto& unknown = parsed.payloads[2];
        CHECK(unknown.id == 1100 && unknown.config.codec_data == 0);
        CHECK(unknown.config.discard_unknown && !unknown.config.frame_aligned);
        CHECK(!unknown.config.priority && !unknown.config.proc_allowed);
        CHECK(unknown.data.start_bit == offset + 2316 && unknown.data.bit_count == 8);
        auto unknown_bits = ooa::BitReader::from_range(unknown.data);
        CHECK(unknown_bits && unknown_bits->read(8, byte) && byte == 0x36);

        const auto& empty = parsed.payloads[3];
        CHECK(empty.id == 31 && empty.config.frame_aligned == false);
        CHECK(!empty.config.priority && !empty.config.proc_allowed);
        CHECK(empty.data.start_bit == offset + 2350 && empty.data.bit_count == 0);

        const auto& protection = parsed.protection;
        CHECK(protection.verification == ooa::EmdfProtectionVerification::unverified);
        CHECK(protection.primary_code == 3 && protection.secondary_code == 2);
        CHECK(protection.primary.start_bit == offset + 2359);
        CHECK(protection.secondary.start_bit == offset + 2487);
        check_protection(protection.primary, 3);
        check_protection(protection.secondary, 2);

        const auto second = ooa::parse_emdf(stream.bytes, result.next_bit, stream.size - result.next_bit);
        CHECK(second.error == EmdfError::none && second.container.payloads.empty());
        CHECK(second.consumed_bits == 56 && second.next_bit == offset + 2576);
        const auto tail = ooa::parse_emdf(stream.bytes, second.next_bit, stream.size - second.next_bit);
        CHECK(tail.error == EmdfError::truncated_sync && tail.next_bit == second.next_bit);
    }
}

void protection_tests() {
    for (unsigned primary = 1; primary <= 3; ++primary) {
        for (unsigned secondary = 0; secondary <= 3; ++secondary) {
            const auto stream = make_container(minimal_body(primary, secondary));
            const auto parsed = ooa::parse_emdf(stream.bytes, 0, stream.size);
            CHECK(parsed.error == EmdfError::none && parsed.container.padding_bits == 2);
            CHECK(parsed.container.protection.primary_code == primary);
            CHECK(parsed.container.protection.secondary_code == secondary);
            check_protection(parsed.container.protection.primary, primary);
            check_protection(parsed.container.protection.secondary, secondary);
        }
    }

    constexpr std::array<unsigned, 8> group_ids{0, 0, 4, 20, 84, 340, 1364, 5460};
    constexpr std::array<unsigned, 8> pad_counts{6, 3, 0, 5, 2, 7, 4, 1};
    for (std::size_t groups = 0; groups < group_ids.size(); ++groups) {
        BitWriter body;
        body.put(0, 5); // Version and key.
        body.put(1, 5); // Payload ID.
        body.put(0, 2); // No sample offset or duration.
        body.put(groups != 0, 1);
        if (groups != 0)
            body.variable(group_ids[groups], 2);
        body.put(0, 3); // No codec data, retain unknown, no frame alignment.
        body.variable(0, 8);
        finish_body(body, 1, 0);
        auto stream = make_container(body);
        const auto parsed = ooa::parse_emdf(stream.bytes, 0, stream.size);
        CHECK(parsed.error == EmdfError::none && parsed.container.padding_bits == pad_counts[groups]);
        if (pad_counts[groups] != 0) {
            stream.bytes.back() |= 1;
            CHECK(ooa::parse_emdf(stream.bytes, 0, stream.size).error == EmdfError::invalid_padding);
        }
    }
}

void check_failure(const BitWriter& stream, std::size_t start, std::size_t count, EmdfError error) {
    const auto parsed = ooa::parse_emdf(stream.bytes, start, count);
    CHECK(parsed.error == error);
    CHECK(parsed.consumed_bits == 0 && parsed.next_bit == start && parsed.container.payloads.empty());
}

void evolution_offset_tests() {
    BitWriter body;
    body.put(0, 5); // Version and key.
    body.put(11, 5);
    body.put(1, 1);
    body.put(2047, 11);
    body.put(0, 1); // End of the Evolution offset.
    body.put(1, 4); // No duration, group or codec data. Discard unknown.
    body.variable(0, 8);
    finish_body(body, 1, 0);
    const auto last = ooa::parse_truehd_evolution(body.bytes);
    CHECK(last.error == EmdfError::none && last.container.payloads.size() == 1);
    CHECK(last.container.payloads.front().config.sample_offset == 2047);

    // The same bit is reserved in EMDF and a continuation in Evolution.
    body.bytes[2] |= 0x02;
    const auto continued = ooa::parse_truehd_evolution(body.bytes);
    CHECK(continued.error == EmdfError::field_overflow && continued.error_bit == 23);
    const auto stream = make_container(body);
    const auto emdf = ooa::parse_emdf(stream.bytes, 0, stream.size);
    CHECK(emdf.error == EmdfError::none && emdf.container.payloads.size() == 1);
    CHECK(emdf.container.payloads.front().config.reserved_after_sample_offset);
}

void evolution_padding_tests() {
    for (bool grouped : {false, true}) {
        BitWriter body;
        body.put(0, 5); // Version and key.
        body.put(11, 5);
        body.put(0, 2); // No offset or duration.
        body.put(grouped, 1);
        if (grouped)
            body.variable(4, 2);
        body.put(0, 1); // No codec data.
        body.put(!grouped, 1); // Discard unknown.
        if (grouped)
            body.put(0, 1); // Not frame aligned.
        body.variable(2, 8);
        body.put(0x1780, 16);
        finish_body(body, 1, 0);

        // The 57- and 64-bit bodies both need eight bytes, or nine when
        // the declared length extends to the byte before EXTRA_DATA parity.
        const auto compact = ooa::parse_truehd_evolution(body.bytes);
        CHECK(compact.error == EmdfError::none);
        CHECK(compact.container.padding_bits == (grouped ? 0 : 7));
        body.put(0, static_cast<unsigned>(72 - body.size));
        const auto aligned = ooa::parse_truehd_evolution(body.bytes);
        CHECK(aligned.error == EmdfError::none && aligned.consumed_bits == 72);
        CHECK(aligned.container.padding_bits == (grouped ? 8 : 15));
        CHECK(aligned.container.payloads.size() == 1);
        CHECK(aligned.container.payloads[0].data.bit_count == 16);
        check_protection(aligned.container.protection.primary, 1);
        const auto emdf = make_container(body);
        check_failure(emdf, 0, emdf.size, EmdfError::invalid_padding);

        for (auto bit = body.size - aligned.container.padding_bits; bit < body.size; ++bit) {
            auto bad = body.bytes;
            bad[bit / 8] |= static_cast<std::uint8_t>(0x80U >> (bit % 8));
            CHECK(ooa::parse_truehd_evolution(bad).error == EmdfError::invalid_padding);
        }
        body.put(0, 16);
        CHECK(ooa::parse_truehd_evolution(body.bytes).error == EmdfError::invalid_padding);
    }
    auto odd = minimal_body();
    odd.bytes.push_back(0); // An extra byte after a body already ending just before parity.
    CHECK(ooa::parse_truehd_evolution(odd.bytes).error == EmdfError::invalid_padding);
}

void boundary_tests() {
    const auto body = detailed_body();
    BitWriter stream;
    stream.put(0x7, 3);
    write_container(stream, body, body.bytes.size());
    for (std::size_t count = 0; count < stream.size - 3; ++count)
        check_failure(stream, 3, count, count < 32 ? EmdfError::truncated_sync : EmdfError::truncated_container);
    for (std::size_t declared = 0; declared < body.bytes.size(); ++declared) {
        BitWriter short_container;
        write_container(short_container, body, declared);
        check_failure(short_container, 0, short_container.size, EmdfError::truncated_syntax);
    }
    check_failure(stream, 0, stream.size, EmdfError::invalid_syncword);
    check_failure(stream, stream.bytes.size() * 8 + 1, 0, EmdfError::invalid_range);
    check_failure(stream, 3, std::numeric_limits<std::size_t>::max(), EmdfError::invalid_range);

    BitWriter extra_byte;
    const auto minimal = minimal_body();
    write_container(extra_byte, minimal, minimal.bytes.size() + 1);
    extra_byte.put(0, 8);
    check_failure(extra_byte, 0, extra_byte.size, EmdfError::invalid_padding);

    const auto bad_protection = make_container(minimal_body(0, 0));
    check_failure(bad_protection, 0, bad_protection.size, EmdfError::invalid_protection_length);

    BitWriter no_terminator;
    no_terminator.put(0, 5); // Version and key.
    no_terminator.put(31, 5); // Escaped payload ID with a missing extension.
    const auto unterminated = make_container(no_terminator);
    check_failure(unterminated, 0, unterminated.size, EmdfError::truncated_syntax);

    for (std::uint64_t version : {1, 2, 3, 23}) {
        BitWriter version_body;
        version_body.extended(version, 2);
        version_body.put(0, 3);
        finish_body(version_body, 1, 0);
        const auto version_stream = make_container(version_body);
        check_failure(version_stream, 0, version_stream.size, EmdfError::unsupported_version);
    }

    constexpr std::size_t max_body_bytes = 65535;
    constexpr std::size_t payload_bytes = max_body_bytes - 7;
    BitWriter max_body;
    max_body.put(0, 5); // Version and key.
    max_body.put(6, 5); // Payload ID.
    max_body.put(0, 6);
    max_body.variable(payload_bytes, 8);
    for (std::size_t i = 0; i < payload_bytes; ++i)
        max_body.put(fixture_byte(i), 8);
    finish_body(max_body, 1, 0);

    const auto max_container = make_container(max_body);
    CHECK(max_container.size == (max_body_bytes + 4) * 8);
    check_failure(max_container, 0, max_container.size - 1, EmdfError::truncated_container);
    const auto parsed = ooa::parse_emdf(max_container.bytes, 0, max_container.size);
    CHECK(parsed.error == EmdfError::none && parsed.container.body_bytes == max_body_bytes);
    CHECK(parsed.consumed_bits == max_container.size && parsed.next_bit == max_container.size);
    CHECK(parsed.container.payloads.size() == 1);
    CHECK(parsed.container.payloads[0].data.bit_count == payload_bytes * 8);
}

void variable_bits_tests() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    BitWriter largest;
    largest.put(0, 2);
    largest.extended(max, 3);
    largest.extended(max, 5);
    largest.put(0, 2); // No sample offset or duration.
    largest.put(1, 1); // Group ID present.
    largest.variable(max, 2);
    largest.put(0, 3);
    largest.variable(0, 8);
    finish_body(largest, 1, 0);
    const auto largest_stream = make_container(largest);
    const auto parsed = ooa::parse_emdf(largest_stream.bytes, 0, largest_stream.size);
    CHECK(parsed.error == EmdfError::none && parsed.container.key_id == max);
    CHECK(parsed.container.payloads.size() == 1 && parsed.container.payloads[0].id == max);
    CHECK(parsed.container.payloads[0].config.group_id == max);

    BitWriter overflow_key;
    overflow_key.put(0, 2);
    overflow_key.put(7, 3);
    overflow_key.variable(max, 3);
    const auto overflow_key_stream = make_container(overflow_key);
    check_failure(overflow_key_stream, 0, overflow_key_stream.size, EmdfError::field_overflow);

    BitWriter overflow_size;
    overflow_size.put(0, 5);
    overflow_size.put(1, 5);
    overflow_size.put(0, 6);
    for (unsigned i = 0; i < 8; ++i)
        overflow_size.put(0x1ff, 9); // 8 value bits, continuation.
    const auto overflow_size_stream = make_container(overflow_size);
    check_failure(overflow_size_stream, 0, overflow_size_stream.size, EmdfError::field_overflow);

    BitWriter oversized_payload;
    oversized_payload.put(0, 5);
    oversized_payload.put(1, 5);
    oversized_payload.put(0, 6);
    oversized_payload.variable(max, 8);
    const auto oversized_payload_stream = make_container(oversized_payload);
    check_failure(oversized_payload_stream, 0, oversized_payload_stream.size, EmdfError::truncated_syntax);

    BitWriter duration;
    duration.put(0, 5);
    duration.put(1, 5);
    duration.put(0, 1); // No sample offset.
    duration.put(1, 1); // Duration exists.
    duration.variable(4196352, 11); // First value with three groups.
    const auto duration_stream = make_container(duration);
    check_failure(duration_stream, 0, duration_stream.size, EmdfError::invalid_duration);
}

} // namespace

int main() {
    try {
        bit_range_tests();
        container_tests();
        protection_tests();
        evolution_offset_tests();
        evolution_padding_tests();
        boundary_tests();
        variable_bits_tests();
        std::cout << "EMDF tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

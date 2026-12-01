#include <ooa/bit_reader.hpp>
#include <ooa/eac3_access_unit.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool condition, const char* expression, int line) {
    if (!condition)
        throw std::runtime_error(std::string("line ") + std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __LINE__)

struct HeaderFields {
    unsigned type = 0;
    unsigned id = 0;
    unsigned bytes = 32;
    unsigned rate = 0;
    unsigned blocks_or_rate2 = 3;
    unsigned mode = 2;
    unsigned lfe = 0;
    unsigned bsid = 16;
};

// Test data encodes only the fixed prefix. Its payload is deliberately opaque.
std::vector<std::uint8_t> frame(HeaderFields fields = {}, bool swapped = false) {
    std::vector<std::uint8_t> result(std::max(fields.bytes, 6U), 0xa5);
    std::size_t position = 0;
    const auto put = [&](unsigned value, unsigned count) {
        for (unsigned bit = count; bit != 0; --bit, ++position) {
            auto& byte = result[position / 8];
            const auto mask = static_cast<std::uint8_t>(1U << (7 - position % 8));
            byte = static_cast<std::uint8_t>((byte & ~mask) | (((value >> (bit - 1)) & 1U) ? mask : 0));
        }
    };
    put(0x0b77, 16);
    put(fields.type, 2);
    put(fields.id, 3);
    put(fields.bytes / 2 - 1, 11);
    put(fields.rate, 2);
    put(fields.blocks_or_rate2, 2);
    put(fields.mode, 3);
    put(fields.lfe, 1);
    put(fields.bsid, 5);
    if (swapped)
        for (std::size_t i = 0; i < result.size(); i += 2)
            std::swap(result[i], result[i + 1]);
    return result;
}

void append(std::vector<std::uint8_t>& target, const std::vector<std::uint8_t>& source) {
    target.insert(target.end(), source.begin(), source.end());
}

void bit_reader_tests() {
    const std::array<std::uint8_t, 12> input{0xb2, 0x6d, 0xf0, 0x17, 0x80, 0x55, 0xaa, 0x89, 0x19, 0xfe, 0x33, 0x04};
    for (std::size_t offset = 0; offset <= input.size() * 8; ++offset) {
        for (unsigned width = 0; width <= 64; ++width) {
            ooa::BitReader reader(input);
            CHECK(reader.skip(offset));
            std::uint64_t result = 0x1234;
            const bool fits = offset + width <= input.size() * 8;
            CHECK(reader.read(width, result) == fits);
            if (fits) {
                std::uint64_t expected = 0;
                for (unsigned bit = 0; bit < width; ++bit)
                    expected = expected * 2 + ((input[(offset + bit) / 8] & (0x80U >> ((offset + bit) % 8))) != 0);
                CHECK(result == expected);
                CHECK(reader.position() == offset + width);
                CHECK(reader.remaining_bits() == input.size() * 8 - offset - width);
            } else {
                CHECK(result == 0x1234);
                CHECK(reader.position() == offset);
            }
        }
    }
    ooa::BitReader reader(input);
    std::uint64_t result = 17;
    CHECK(!reader.read(65, result));
    CHECK(result == 17 && reader.position() == 0);
    CHECK(!reader.skip(std::numeric_limits<std::size_t>::max()));
    CHECK(reader.skip(3));
    CHECK(reader.align_to_byte());
    CHECK(reader.position() == 8);
    CHECK(reader.read(8, result) && result == 0x6d);
    CHECK(reader.skip(reader.remaining_bits()));
    CHECK(reader.align_to_byte());
    CHECK(!reader.read(1, result));
    CHECK(reader.read(0, result) && result == 0);
    ooa::BitReader empty({});
    CHECK(empty.remaining_bits() == 0 && empty.align_to_byte());
    CHECK(!empty.skip(1));
    const std::array<std::uint8_t, 8> ones{255, 255, 255, 255, 255, 255, 255, 255};
    ooa::BitReader all_ones(ones);
    CHECK(all_ones.read(64, result) && result == std::numeric_limits<std::uint64_t>::max());
}

void header_tests() {
    constexpr std::array rates{48000U, 44100U, 32000U};
    constexpr std::array blocks{1U, 2U, 3U, 6U};
    for (unsigned type = 0; type < 3; ++type)
        for (unsigned id = 0; id < 8; ++id)
            for (unsigned rate = 0; rate < 3; ++rate)
                for (unsigned count = 0; count < 4; ++count)
                    for (unsigned mode = 0; mode < 8; ++mode)
                        for (unsigned lfe = 0; lfe < 2; ++lfe)
                            for (bool swapped : {false, true}) {
                                const auto bytes = frame({type, id, 32, rate, count, mode, lfe, 16}, swapped);
                                const auto parsed = ooa::parse_eac3_syncframe_header(bytes);
                                CHECK(parsed.error == ooa::Eac3Error::none);
                                CHECK(static_cast<unsigned>(parsed.header.stream_type) == type);
                                CHECK(parsed.header.substream_id == id);
                                CHECK(parsed.header.frame_bytes == 32);
                                CHECK(parsed.header.sample_rate_hz == rates[rate]);
                                CHECK(parsed.header.audio_blocks == blocks[count]);
                                CHECK(parsed.header.sample_count() == blocks[count] * 256);
                                CHECK(parsed.header.audio_coding_mode == mode);
                                CHECK(parsed.header.lfe_on == (lfe != 0));
                                CHECK(parsed.header.byte_order == (swapped ? ooa::Eac3ByteOrder::word_swapped : ooa::Eac3ByteOrder::big_endian));
                            }
    for (unsigned bsid = 11; bsid < 32; ++bsid) {
        auto fields = HeaderFields{};
        fields.bsid = bsid;
        const auto parsed = ooa::parse_eac3_syncframe_header(frame(fields));
        CHECK(parsed.error == (bsid <= 16 ? ooa::Eac3Error::none : ooa::Eac3Error::unsupported_bitstream_id));
        if (parsed.error == ooa::Eac3Error::none)
            CHECK(parsed.header.bitstream_id == bsid);
    }
    for (unsigned rate2 = 0; rate2 < 4; ++rate2) {
        auto fields = HeaderFields{};
        fields.rate = 3;
        fields.blocks_or_rate2 = rate2;
        const auto parsed = ooa::parse_eac3_syncframe_header(frame(fields));
        CHECK(parsed.error == (rate2 == 3 ? ooa::Eac3Error::reserved_sample_rate : ooa::Eac3Error::none));
        if (rate2 != 3) {
            CHECK(parsed.header.sample_rate_hz == rates[rate2] / 2);
            CHECK(parsed.header.audio_blocks == 6);
        }
    }
    auto fields = HeaderFields{};
    fields.type = 3;
    CHECK(ooa::parse_eac3_syncframe_header(frame(fields)).error == ooa::Eac3Error::reserved_stream_type);
    for (unsigned size : {2U, 4U, 6U, 8U, 4096U}) {
        fields = {};
        fields.bytes = size;
        const auto parsed = ooa::parse_eac3_syncframe_header(frame(fields));
        CHECK(parsed.error == (size < 8 ? ooa::Eac3Error::invalid_frame_size : ooa::Eac3Error::none));
        if (size >= 8)
            CHECK(parsed.header.frame_bytes == size);
    }
    const std::array<std::uint8_t, 6> literal{0x0b, 0x77, 0x02, 0xff, 0x34, 0x80};
    const auto parsed = ooa::parse_eac3_syncframe_header(literal);
    CHECK(parsed.error == ooa::Eac3Error::none);
    CHECK(parsed.header.frame_bytes == 1536 && parsed.header.audio_blocks == 6);
    CHECK(parsed.header.sample_rate_hz == 48000 && parsed.header.audio_coding_mode == 2);
    for (std::size_t length = 0; length < literal.size(); ++length)
        CHECK(ooa::parse_eac3_syncframe_header(std::span(literal).first(length)).error == ooa::Eac3Error::truncated_header);
    auto bad_sync = frame();
    bad_sync[0] = 0x80;
    CHECK(ooa::parse_eac3_syncframe_header(bad_sync).error == ooa::Eac3Error::invalid_syncword);
}

void ac3_header_tests() {
    // Low size codes in words, in 48/44.1/32 kHz order (TS 102 366 Table 4.13).
    constexpr unsigned sizes[][3]{
        {64,69,96}, {80,87,120}, {96,104,144}, {112,121,168}, {128,139,192},
        {160,174,240}, {192,208,288}, {224,243,336}, {256,278,384}, {320,348,480},
        {384,417,576}, {448,487,672}, {512,557,768}, {640,696,960}, {768,835,1152},
        {896,975,1344}, {1024,1114,1536}, {1152,1253,1728}, {1280,1393,1920}};
    constexpr unsigned rates[]{48000, 44100, 32000};
    constexpr unsigned lfe_mask[]{16, 16, 4, 4, 4, 1, 4, 1};
    for (unsigned rate = 0; rate < 3; ++rate) {
        for (unsigned code = 0; code < 38; ++code) {
            for (unsigned bsid = 0; bsid <= 10; ++bsid) {
                const unsigned mode = (code + bsid) % 8;
                const bool lfe = (code + rate) % 2;
                // Set every mix-level field opposite to lfeon.
                const auto channel = (mode << 5) | (lfe ? lfe_mask[mode] : 31 ^ lfe_mask[mode]);
                std::array<std::uint8_t, 8> prefix{0x0b, 0x77, 0xb2, 0xe3,
                    static_cast<std::uint8_t>((rate << 6) | code), static_cast<std::uint8_t>(bsid << 3),
                    static_cast<std::uint8_t>(channel), 0};
                for (bool swapped : {false, true}) {
                    if (swapped)
                        for (std::size_t i = 0; i < prefix.size(); i += 2) std::swap(prefix[i], prefix[i + 1]);
                    const unsigned minimum = swapped ? 8 : 7;
                    const auto parsed = ooa::parse_eac3_syncframe_header(std::span(prefix).first(minimum));
                    CHECK(parsed.error == ooa::Eac3Error::none);
                    const auto& h = parsed.header;
                    CHECK(h.stream_type == ooa::Eac3StreamType::ac3_core && h.substream_id == 0);
                    CHECK(h.sample_count() == 1536 && h.audio_blocks == 6 && h.bitstream_id == bsid);
                    CHECK(h.frame_bytes == 2 * (sizes[code / 2][rate] + (rate == 1 ? code % 2 : 0)));
                    CHECK(h.sample_rate_hz == rates[rate] >> (bsid > 8 ? bsid - 8 : 0));
                    CHECK(h.audio_coding_mode == mode && h.lfe_on == lfe);
                    CHECK(ooa::parse_eac3_syncframe_header(std::span(prefix).first(minimum - 1)).error
                          == ooa::Eac3Error::truncated_header);
                }
            }
        }
    }

    std::vector<std::uint8_t> ac3(128);
    ac3[0] = 0x0b; ac3[1] = 0x77; ac3[5] = 8 << 3; ac3[6] = 0x20;
    auto mixed = ac3;
    append(mixed, frame({1, 0}));
    const auto group = ooa::inspect_eac3_access_unit(mixed);
    CHECK(group.error == ooa::Eac3Error::none && group.info.syncframe_count == 2);
    CHECK(group.info.independent_substreams == 1 && group.info.dependent_substreams == 1);
    CHECK(group.info.samples_per_substream == 1536 && group.info.time_groups == 1);
    CHECK(group.info.programmes[0].stream_type == ooa::Eac3StreamType::ac3_core);
    CHECK(group.info.programmes[0].dependent_substreams == 1);
    for (unsigned code = 38; code < 64; ++code) {
        ac3[4] = static_cast<std::uint8_t>(code);
        ooa::Eac3SyncframeReader reader(ac3);
        CHECK(reader.next().error == ooa::Eac3Error::invalid_frame_size && reader.position() == 0);
    }
    ac3[4] = 3 << 6;
    CHECK(ooa::parse_eac3_syncframe_header(ac3).error == ooa::Eac3Error::reserved_sample_rate);
}

void framing_tests() {
    auto first = frame();
    first[12] = 0x0b;
    first[13] = 0x77;
    auto second_fields = HeaderFields{};
    second_fields.bytes = 96;
    second_fields.rate = 1;
    const auto second = frame(second_fields, true);
    auto data = first;
    append(data, second);
    ooa::Eac3SyncframeReader reader(data);
    auto parsed = reader.next();
    CHECK(parsed.error == ooa::Eac3Error::none && parsed.byte_offset == 0);
    CHECK(parsed.frame.bytes.data() == data.data() && parsed.frame.bytes.size() == 32);
    CHECK(reader.position() == 32);
    parsed = reader.next();
    CHECK(parsed.error == ooa::Eac3Error::none && parsed.byte_offset == 32);
    CHECK(parsed.frame.bytes.data() == data.data() + 32 && parsed.frame.bytes.size() == 96);
    CHECK(parsed.frame.header.byte_order == ooa::Eac3ByteOrder::word_swapped);
    CHECK(reader.next().error == ooa::Eac3Error::end_of_input && reader.position() == data.size());
    for (std::size_t size = 1; size < first.size(); ++size) {
        ooa::Eac3SyncframeReader truncated{std::span(first).first(size)};
        const auto error = size < 6 ? ooa::Eac3Error::truncated_header : ooa::Eac3Error::truncated_frame;
        CHECK(truncated.next().error == error);
        CHECK(truncated.position() == 0 && truncated.next().error == error);
    }
    data = first;
    append(data, std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0});
    append(data, second);
    ooa::Eac3SyncframeReader garbage(data);
    CHECK(garbage.next().error == ooa::Eac3Error::none);
    CHECK(garbage.next().error == ooa::Eac3Error::invalid_syncword);
    CHECK(garbage.position() == 32);
    ooa::Eac3SyncframeReader empty({});
    CHECK(empty.next().error == ooa::Eac3Error::end_of_input);
}

void access_unit_tests() {
    using Error = ooa::Eac3Error;
    using ooa::Eac3StreamType;
    CHECK(ooa::inspect_eac3_access_unit({}).error == Error::invalid_block_count);
    auto single = ooa::inspect_eac3_access_unit(frame());
    CHECK(single.error == Error::none && single.info.samples_per_substream == 1536);
    CHECK(single.info.independent_substreams == 1 && single.info.dependent_substreams == 0);
    const std::vector<std::vector<unsigned>> combinations{{3}, {2, 2}, {1, 1, 1}, {0, 0, 0, 0, 0, 0}, {0, 1, 2}};
    for (const auto& combination : combinations) {
        std::vector<std::uint8_t> sample;
        for (auto block_code : combination) {
            append(sample, frame({0, 0, 32, 0, block_code, 7, 1, 16}));
            append(sample, frame({1, 0, 48, 0, block_code, 2, 0, 16}));
            append(sample, frame({1, 1, 64, 0, block_code, 1, 0, 16}));
            append(sample, frame({0, 1, 96, 0, block_code, 2, 0, 16}));
            append(sample, frame({1, 0, 128, 0, block_code, 1, 0, 16}));
        }
        const auto inspected = ooa::inspect_eac3_access_unit(sample);
        CHECK(inspected.error == Error::none);
        CHECK(inspected.info.syncframe_count == combination.size() * 5);
        CHECK(inspected.info.independent_substreams == 2 && inspected.info.dependent_substreams == 3);
        CHECK(inspected.info.samples_per_substream == 1536 && inspected.info.sample_rate_hz == 48000);
        // Dependents belong to the preceding independent substream of their group.
        CHECK(inspected.info.time_groups == combination.size());
        CHECK(inspected.info.programmes[0].stream_type == Eac3StreamType::independent);
        CHECK(inspected.info.programmes[0].dependent_substreams == 2);
        CHECK(inspected.info.programmes[1].stream_type == Eac3StreamType::independent);
        CHECK(inspected.info.programmes[1].dependent_substreams == 1);
        sample.pop_back();
        CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::truncated_frame);
    }
    auto sample = frame({1, 0});
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::invalid_substream_order);
    CHECK(ooa::inspect_eac3_access_unit(frame({0, 1})).error == Error::invalid_substream_order);
    sample = frame();
    append(sample, frame({1, 1}));
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::invalid_substream_order);
    sample = frame({2, 0});
    const auto converted = ooa::inspect_eac3_access_unit(sample);
    CHECK(converted.error == Error::none);
    CHECK(converted.info.programmes[0].stream_type == Eac3StreamType::converted_from_ac3);
    append(sample, frame({1, 0}));
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::invalid_substream_order);
    sample = frame();
    append(sample, frame({0, 2}));
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::invalid_substream_order);
    sample = frame();
    append(sample, frame({1, 0, 32, 1}));
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::inconsistent_substream_configuration);
    sample = frame();
    append(sample, frame({1, 0, 32, 0, 2}));
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::invalid_block_count);
    sample = frame({0, 0, 32, 0, 2});
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::invalid_block_count);
    append(sample, frame());
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::invalid_block_count);
    sample = frame({0, 0, 32, 0, 2});
    append(sample, frame({1, 0, 32, 0, 2}));
    append(sample, frame({0, 0, 32, 0, 2}));
    auto inspected = ooa::inspect_eac3_access_unit(sample);
    CHECK(inspected.error == Error::inconsistent_substream_configuration && inspected.byte_offset == sample.size());
    sample = frame({0, 0, 32, 0, 2});
    append(sample, frame({0, 0, 32, 0, 2, 1}));
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::inconsistent_substream_configuration);
    sample = frame({0, 0, 32, 0, 2});
    append(sample, frame({0, 0, 32, 0, 2}));
    append(sample, frame({1, 0, 32, 0, 2}));
    CHECK(ooa::inspect_eac3_access_unit(sample).error == Error::inconsistent_substream_configuration);
    sample.clear();
    for (unsigned group = 0; group < 6; ++group)
        for (unsigned independent = 0; independent < 8; ++independent) {
            append(sample, frame({0, independent, 32, 0, 0}));
            for (unsigned dependent = 0; dependent < 8; ++dependent)
                append(sample, frame({1, dependent, 32, 0, 0}));
        }
    inspected = ooa::inspect_eac3_access_unit(sample);
    CHECK(inspected.error == Error::none && inspected.info.syncframe_count == 432);
    CHECK(inspected.info.independent_substreams == 8 && inspected.info.dependent_substreams == 64);
    CHECK(inspected.info.time_groups == 6);
    for (const auto& programme : inspected.info.programmes)
        CHECK(programme.stream_type == Eac3StreamType::independent && programme.dependent_substreams == 8);
}

// Optional oracle mode: one TSV row per real encoded syncframe.
void inspect_file(const char* path) {
    std::ifstream input(path, std::ios::binary);
    CHECK(input.is_open());
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
    CHECK(!bytes.empty());
    ooa::Eac3SyncframeReader reader(bytes);
    for (;;) {
        const auto parsed = reader.next();
        if (parsed.error == ooa::Eac3Error::end_of_input)
            break;
        CHECK(parsed.error == ooa::Eac3Error::none);
        const auto& header = parsed.frame.header;
        std::cout << parsed.byte_offset << '\t' << header.frame_bytes << '\t'
                  << header.sample_rate_hz << '\t' << header.sample_count() << '\t'
                  << static_cast<unsigned>(header.audio_coding_mode) << '\t' << header.lfe_on << '\n';
        if (header.stream_type != ooa::Eac3StreamType::dependent && header.substream_id == 0 && header.audio_blocks == 6)
            CHECK(ooa::inspect_eac3_access_unit(parsed.frame.bytes).error == ooa::Eac3Error::none);
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "--inspect") {
            inspect_file(argv[2]);
            return 0;
        }
        CHECK(argc == 1);
        bit_reader_tests();
        header_tests();
        ac3_header_tests();
        framing_tests();
        access_unit_tests();
        std::cout << "access_unit_tests: 5 groups passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "access_unit_tests: " << error.what() << '\n';
        return 1;
    }
}

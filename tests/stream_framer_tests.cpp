// SPDX-License-Identifier: Apache-2.0
#include "ooa/eac3_stream_framer.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void check(bool condition, const char* expression, int line) {
    if (!condition)
        throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __LINE__)

// Fixed-prefix fixture; the opaque body exercises framing, not audio decoding.
std::vector<std::uint8_t> frame(unsigned size, unsigned block_code, bool swapped) {
    std::vector<std::uint8_t> data(size);
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<std::uint8_t>(i * 17U);
    const auto size_code = size / 2 - 1;
    data[0] = 0x0b;
    data[1] = 0x77;
    data[2] = static_cast<std::uint8_t>(size_code >> 8);
    data[3] = static_cast<std::uint8_t>(size_code);
    data[4] = static_cast<std::uint8_t>(0x40U | block_code << 4 | 2U << 1);
    data[5] = 0x80;
    if (size > 10) {
        data[7] = 0x0b;
        data[8] = 0x77;
    }
    if (swapped)
        for (std::size_t i = 0; i < data.size(); i += 2)
            std::swap(data[i], data[i + 1]);
    return data;
}

void chunk_equivalence(std::span<const std::uint8_t> stream, std::uint32_t seed,
                       std::size_t maximum_chunk) {
    ooa::Eac3SyncframeReader reference(stream);
    ooa::Eac3StreamFramer incremental;
    std::size_t supplied = 0;
    std::size_t delivered = 0;
    while (supplied < stream.size()) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        auto chunk = stream.subspan(supplied, std::min(stream.size() - supplied,
            maximum_chunk == 0 ? stream.size() : 1 + seed % maximum_chunk));
        const auto supplied_count = chunk.size();
        while (!chunk.empty()) {
            const auto result = incremental.push(chunk);
            CHECK(result.consumed_bytes > 0 && result.consumed_bytes <= chunk.size());
            CHECK(result.error == ooa::Eac3Error::none);
            CHECK(result.status == ooa::Eac3FramingStatus::frame_ready
                  || result.status == ooa::Eac3FramingStatus::need_input);
            if (result.status == ooa::Eac3FramingStatus::frame_ready) {
                const auto expected = reference.next();
                CHECK(expected.error == ooa::Eac3Error::none);
                CHECK(result.byte_offset == expected.byte_offset);
                CHECK(result.frame.header.stream_type == expected.frame.header.stream_type);
                CHECK(result.frame.header.frame_bytes == expected.frame.header.frame_bytes);
                CHECK(result.frame.header.byte_order == expected.frame.header.byte_order);
                CHECK(result.frame.header.sample_count() == expected.frame.header.sample_count());
                CHECK(result.frame.header.sample_rate_hz == expected.frame.header.sample_rate_hz);
                CHECK(std::equal(result.frame.bytes.begin(), result.frame.bytes.end(),
                                 expected.frame.bytes.begin(), expected.frame.bytes.end()));
                ++delivered;
            } else {
                CHECK(result.consumed_bytes == chunk.size());
                CHECK(result.frame.bytes.empty());
            }
            chunk = chunk.subspan(result.consumed_bytes);
        }
        supplied += supplied_count;
    }
    CHECK(reference.next().error == ooa::Eac3Error::end_of_input);
    const auto end = incremental.finish();
    CHECK(end.status == ooa::Eac3FramingStatus::end);
    CHECK(end.byte_offset == stream.size());
    CHECK(incremental.finish().status == ooa::Eac3FramingStatus::end);
    CHECK(incremental.push(stream).status == ooa::Eac3FramingStatus::invalid_state);
    CHECK(delivered != 0 || stream.empty());
}

void chunk_tests() {
    std::vector<std::uint8_t> stream;
    for (unsigned blocks = 0; blocks != 4; ++blocks)
        for (bool swapped : {false, true})
            for (unsigned bytes : {8U, 30U, 200U, 222U, 4096U}) {
                const auto data = frame(bytes, blocks, swapped);
                stream.insert(stream.end(), data.begin(), data.end());
            }
    // 44.1 kHz, high size code of the 32 kbit/s pair, followed by E-AC-3.
    std::vector<std::uint8_t> ac3(140);
    ac3[0] = 0x0b; ac3[1] = 0x77; ac3[4] = 0x41; ac3[5] = 0x40; ac3[6] = 0xe1;
    for (bool swapped : {false, true}) {
        if (swapped)
            for (std::size_t i = 0; i < ac3.size(); i += 2) std::swap(ac3[i], ac3[i + 1]);
        stream.insert(stream.end(), ac3.begin(), ac3.end());
        auto dependent = frame(200, 3, false);
        dependent[2] |= 0x40;
        stream.insert(stream.end(), dependent.begin(), dependent.end());
        for (std::size_t n = 1; n < ac3.size(); ++n) {
            ooa::Eac3StreamFramer partial;
            CHECK(partial.push(std::span(ac3).first(n)).consumed_bytes == n);
            CHECK(partial.finish().error == (n < (swapped ? 8u : 7u) ?
                  ooa::Eac3Error::truncated_header : ooa::Eac3Error::truncated_frame));
        }
    }
    chunk_equivalence(stream, 1, 0);
    chunk_equivalence(stream, 1, 1);
    for (std::uint32_t seed = 1; seed != 20; ++seed)
        chunk_equivalence(stream, seed * 173U, 517);
    chunk_equivalence({}, 1, 1);

    ooa::Eac3StreamFramer framer;
    auto data = frame(200, 2, false);
    CHECK(framer.push({}).status == ooa::Eac3FramingStatus::need_input);
    const auto result = framer.push(data);
    CHECK(result.status == ooa::Eac3FramingStatus::frame_ready);
    const auto snapshot = data;
    std::fill(data.begin(), data.end(), 0);
    CHECK(std::equal(result.frame.bytes.begin(), result.frame.bytes.end(), snapshot.begin()));
    CHECK(framer.finish().status == ooa::Eac3FramingStatus::end);
    CHECK(std::equal(result.frame.bytes.begin(), result.frame.bytes.end(), snapshot.begin()));
    CHECK(framer.push(snapshot).consumed_bytes == 0);
    framer.reset();
    const auto replay = framer.push(snapshot);
    CHECK(replay.status == ooa::Eac3FramingStatus::frame_ready && replay.byte_offset == 0);
}

void failure_tests() {
    const auto complete = frame(222, 3, false);
    for (std::size_t prefix = 1; prefix < complete.size(); ++prefix) {
        ooa::Eac3StreamFramer framer;
        const auto partial = framer.push(std::span(complete).first(prefix));
        CHECK(partial.status == ooa::Eac3FramingStatus::need_input);
        CHECK(partial.consumed_bytes == prefix);
        const auto eof = framer.finish();
        CHECK(eof.status == ooa::Eac3FramingStatus::error && eof.byte_offset == 0);
        CHECK(eof.error == (prefix < 6 ? ooa::Eac3Error::truncated_header
                                      : ooa::Eac3Error::truncated_frame));
        CHECK(framer.push(complete).consumed_bytes == 0);
        CHECK(framer.finish().error == eof.error);
        framer.reset();
        CHECK(framer.push(complete).status == ooa::Eac3FramingStatus::frame_ready);
    }

    auto invalid = complete;
    invalid[0] = 0;
    ooa::Eac3StreamFramer framer;
    CHECK(framer.push(complete).status == ooa::Eac3FramingStatus::frame_ready);
    CHECK(framer.push(std::span(invalid).first(3)).consumed_bytes == 3);
    const auto error = framer.push(std::span(invalid).subspan(3));
    CHECK(error.status == ooa::Eac3FramingStatus::error);
    CHECK(error.consumed_bytes == 3 && error.byte_offset == complete.size());
    CHECK(error.error == ooa::Eac3Error::invalid_syncword);
    const auto still_failed = framer.push(complete);
    CHECK(still_failed.status == ooa::Eac3FramingStatus::error);
    CHECK(still_failed.consumed_bytes == 0 && still_failed.byte_offset == complete.size());
    CHECK(framer.finish().error == error.error);
    framer.reset();
    CHECK(framer.push(complete).status == ooa::Eac3FramingStatus::frame_ready);

    framer.reset();
    CHECK(framer.push(std::span(complete).first(1)).status == ooa::Eac3FramingStatus::need_input);
    framer.reset();
    CHECK(framer.push(complete).byte_offset == 0);
}

} // namespace

int main(int argc, char** argv) {
    try {
        chunk_tests();
        failure_tests();
        if (argc == 2) {
            std::ifstream input(argv[1], std::ios::binary);
            CHECK(input.is_open());
            const std::vector<std::uint8_t> bytes{
                std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
            CHECK(!bytes.empty());
            chunk_equivalence(bytes, 853, 251);
        }
        std::cout << "Incremental frame delivery, EOF and reset checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

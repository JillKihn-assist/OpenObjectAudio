// SPDX-License-Identifier: Apache-2.0
// Shared pieces of the parser fuzz targets: the record layout that lets one
// input carry several payloads for a stateful parser, and the check that turns
// a broken parser contract into a crash the fuzzer keeps.
#pragma once

#include <ooa/bit_reader.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>

namespace ooa::fuzz {

// A failed contract is a finding: report it and abort, so libFuzzer saves the input.
[[noreturn]] inline void contract_failed(const char* expression, const char* file, int line) {
    std::fprintf(stderr, "%s:%d: parser contract failed: %s\n", file, line, expression);
    std::fflush(stderr);
#ifdef _WIN32
    std::_Exit(3); // Replay only on Windows: fail the test without an error-report dialog.
#else
    std::abort();
#endif
}
#define OOA_FUZZ_CHECK(x) ((x) ? void(0) : ::ooa::fuzz::contract_failed(#x, __FILE__, __LINE__))

// An input read as consecutive records: a little-endian 16-bit length, then
// that many bytes (fewer when the input ends first). A record that is cut short
// still counts, so every input reads as at least one record.
class Records {
public:
    explicit Records(std::span<const std::uint8_t> input) noexcept : rest_(input) {}

    bool next(std::span<const std::uint8_t>& record) noexcept {
        if (done_)
            return false;
        if (rest_.size() < 2) {
            record = rest_;
            rest_ = {};
            done_ = true;
            return true;
        }
        const std::size_t length = rest_[0] | static_cast<std::size_t>(rest_[1]) << 8;
        rest_ = rest_.subspan(2);
        const auto taken = length < rest_.size() ? length : rest_.size();
        record = rest_.first(taken);
        rest_ = rest_.subspan(taken);
        done_ = rest_.empty();
        return true;
    }

private:
    std::span<const std::uint8_t> rest_;
    bool done_{};
};

// A record as a bit range: its first byte holds the start bit (low three bits)
// and the bits dropped from the end (next three bits); the rest is the data.
// Parsers that take a bit range are thus fed unaligned starts and ends. Bit 6
// is left to the stateful targets (OAMD, JOC), which reset before the record.
inline BitRange bit_range(std::span<const std::uint8_t> record) noexcept {
    if (record.empty())
        return {};
    const unsigned start = record[0] & 7U;
    const unsigned dropped = (record[0] >> 3) & 7U;
    const auto bytes = record.subspan(1);
    const auto bits = bytes.size() * 8;
    if (bits < start + dropped)
        return {bytes, 0, 0};
    return {bytes, start, bits - start - dropped};
}

// Whether a range a parser returned lies within the bits it was given.
inline bool within(BitRange inner, BitRange outer) noexcept {
    return inner.bytes.data() == outer.bytes.data() && inner.bytes.size() == outer.bytes.size() &&
           inner.start_bit >= outer.start_bit && inner.bit_count <= outer.bit_count &&
           inner.start_bit - outer.start_bit <= outer.bit_count - inner.bit_count;
}

} // namespace ooa::fuzz

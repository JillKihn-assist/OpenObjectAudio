// SPDX-License-Identifier: Apache-2.0
// EMDF containers (ETSI TS 102 366 Annex H). Each record of the input is a bit
// range read as a chain of containers, as a syncframe's EMDF region is read.
#include "fuzz_support.hpp"

#include <ooa/emdf.hpp>

namespace {
using namespace ooa;
using ooa::fuzz::within;

void check_range(BitRange inner, BitRange container) {
    OOA_FUZZ_CHECK(within(inner, container));
}

void chain(BitRange range) {
    const std::size_t end = range.start_bit + range.bit_count;
    std::size_t at = range.start_bit;
    for (unsigned containers = 0; at < end; ++containers) {
        const auto result = parse_emdf(range.bytes, at, end - at);
        if (result.error != EmdfError::none) {
            OOA_FUZZ_CHECK(result.consumed_bits == 0 && result.next_bit == at);
            OOA_FUZZ_CHECK(result.container.payloads.empty());
            OOA_FUZZ_CHECK(result.error_bit <= range.bytes.size() * 8);
            return;
        }
        const auto& c = result.container;
        OOA_FUZZ_CHECK(result.consumed_bits == 32 + static_cast<std::size_t>(c.body_bytes) * 8);
        OOA_FUZZ_CHECK(result.next_bit == at + result.consumed_bits);
        OOA_FUZZ_CHECK(result.next_bit <= end);
        OOA_FUZZ_CHECK(c.version == 0);
        OOA_FUZZ_CHECK(c.padding_bits < 8);
        const BitRange whole{range.bytes, at, result.consumed_bits};
        for (const auto& payload : c.payloads) {
            OOA_FUZZ_CHECK(payload.id != 0);
            OOA_FUZZ_CHECK(payload.data.bit_count % 8 == 0);
            check_range(payload.data, whole);
        }
        check_range(c.protection.primary, whole);
        check_range(c.protection.secondary, whole);
        // A container consumes at least its sync header, so the chain ends.
        at = result.next_bit;
        OOA_FUZZ_CHECK(containers < range.bit_count / 32 + 1);
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    ooa::fuzz::Records records({data, size});
    std::span<const std::uint8_t> record;
    while (records.next(record))
        chain(ooa::fuzz::bit_range(record));
    return 0;
}

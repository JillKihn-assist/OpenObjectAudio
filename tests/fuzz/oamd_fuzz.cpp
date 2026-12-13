// SPDX-License-Identifier: Apache-2.0
// OAMD payloads (ETSI TS 103 420 §5.6) through one decoder, as one programme's
// consecutive frames: each record is a payload bit range, and bit 6 of its first
// byte resets the decoder before it, as a seek does.
#include "fuzz_support.hpp"

#include <ooa/oamd.hpp>

#include <variant>

namespace {
using namespace ooa;

void check_slice(const OamdSlice& slice, std::size_t bits) {
    OOA_FUZZ_CHECK(slice.offset <= bits && slice.bit_count <= bits - slice.offset);
}

void check_frame(const OamdFrame& frame, std::size_t bits) {
    OOA_FUZZ_CHECK(frame.payload.size() * 8 >= bits && frame.payload.size() * 8 < bits + 8);
    check_slice(frame.program.reserved_data, bits);
    for (const auto& issue : frame.issues)
        OOA_FUZZ_CHECK(issue.bit <= bits);
    for (const auto& element : frame.elements) {
        check_slice(element.body, bits);
        if (const auto* objects = std::get_if<OamdObjects>(&element.data)) {
            for (const auto& update : objects->updates) {
                OOA_FUZZ_CHECK(update.objects.size() == frame.program.slots.size());
                for (const auto& object : update.objects) {
                    check_slice(object.additional_table_data, bits);
                    (void)object.standard_position();
                }
            }
        } else if (const auto* extension = std::get_if<OamdExtension>(&element.data)) {
            if (extension->object_element_index)
                OOA_FUZZ_CHECK(*extension->object_element_index < frame.elements.size());
        }
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    OamdDecoder decoder;
    ooa::fuzz::Records records({data, size});
    std::span<const std::uint8_t> record;
    while (records.next(record)) {
        if (!record.empty() && (record[0] & 0x40))
            decoder.reset();
        const auto range = ooa::fuzz::bit_range(record);
        const auto result = decoder.decode(range);
        if (result.error == OamdError::none) {
            OOA_FUZZ_CHECK(result.consumed_bits == range.bit_count);
            check_frame(result.frame, range.bit_count);
        } else {
            OOA_FUZZ_CHECK(result.consumed_bits == 0);
            OOA_FUZZ_CHECK(result.error_bit <= range.bit_count);
        }
    }
    return 0;
}

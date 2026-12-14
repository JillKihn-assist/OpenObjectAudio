// SPDX-License-Identifier: Apache-2.0
// IAMF OBU framing and descriptor OBUs (IAMF v2.0.0 sections 3.2 to 3.7) as
// IamfReader, describe_iamf() and the CLI read them. The first input byte picks
// a cut point; the rest is the stream. A prefix that already answers must give
// the answer the whole stream gives.
#include "../../src/iamf/obu.hpp"
#include "fuzz_support.hpp"

namespace {
using namespace ooa;
using namespace ooa::iamf_detail;

bool same(const IamfDescriptors& a, const IamfDescriptors& b) {
    return a.primary_profile == b.primary_profile && a.additional_profile == b.additional_profile &&
           a.codecs.size() == b.codecs.size() && a.elements.size() == b.elements.size() &&
           a.presentations.size() == b.presentations.size() && a.descriptor_bytes == b.descriptor_bytes;
}

void walk(std::span<const std::uint8_t> stream) {
    std::size_t at = 0;
    for (unsigned count = 0; at < stream.size(); ++count) {
        Obu obu;
        const auto rest = stream.subspan(at);
        if (frame_obu(rest, obu) != Framing::complete)
            return;
        OOA_FUZZ_CHECK(obu.header >= 2 && obu.header <= 9);
        OOA_FUZZ_CHECK(obu.size() <= rest.size() && obu.size() <= obu_max_size);
        OOA_FUZZ_CHECK(obu.body >= obu.header && obu.body <= obu.size());
        const auto payload = rest.subspan(obu.body, obu.size() - obu.body);
        // The payload parsers stand alone: whatever OBU precedes them.
        if (obu.type == obu_codec_config)
            (void)parse_codec_config(payload);
        else if (obu.type == obu_audio_element)
            (void)parse_audio_element(payload);
        else if (obu.type == obu_mix_presentation)
            (void)parse_mix_presentation(payload);
        at += obu.size();
        OOA_FUZZ_CHECK(count < stream.size());
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0)
        return 0;
    const std::span<const std::uint8_t> stream(data + 1, size - 1);
    // Scale across the entire stream, including both endpoints, without overflowing size_t.
    const auto cut = (stream.size() / 255) * data[0] + (stream.size() % 255) * data[0] / 255;

    IamfDescriptors whole;
    IamfDiagnostic whole_diagnostic;
    const auto status = describe_iamf(stream, true, whole, whole_diagnostic);
    OOA_FUZZ_CHECK(status == IamfStatus::ok || status == IamfStatus::invalid_data ||
                   status == IamfStatus::resource_limit);
    if (status == IamfStatus::ok) {
        OOA_FUZZ_CHECK(whole.descriptor_bytes <= stream.size());
        OOA_FUZZ_CHECK(sequence_start(stream) == SequenceStart::iamf);
        for (const auto& presentation : whole.presentations)
            (void)presentation_precheck(whole, presentation.id);
        (void)presentation_precheck(whole, 0xffffffffU);
    } else {
        OOA_FUZZ_CHECK(whole_diagnostic.status == status);
        OOA_FUZZ_CHECK(whole_diagnostic.byte_offset <= stream.size());
        OOA_FUZZ_CHECK(!whole_diagnostic.message.empty());
    }

    // A prefix read as more to come: need_input, or the whole stream's answer.
    IamfDescriptors part;
    IamfDiagnostic part_diagnostic;
    const auto partial = describe_iamf(stream.first(cut), false, part, part_diagnostic);
    if (partial == IamfStatus::ok) {
        OOA_FUZZ_CHECK(status == IamfStatus::ok && same(part, whole));
    } else if (partial != IamfStatus::need_input) {
        OOA_FUZZ_CHECK(partial == status && part_diagnostic.byte_offset == whole_diagnostic.byte_offset);
    }
    const auto start = sequence_start(stream.first(cut));
    if (start != SequenceStart::need_more)
        OOA_FUZZ_CHECK(start == sequence_start(stream));

    walk(stream);
    return 0;
}

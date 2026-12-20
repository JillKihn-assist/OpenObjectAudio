// SPDX-License-Identifier: Apache-2.0
#include "mono_decoder.hpp"
#include "asf.hpp"

namespace ooa::ac4 {

std::string_view MonoDecoder::decode(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                     std::span<float, samples> output) {
    const auto& frame = info.frame;
    if (frame.frame_rate_index != 13) return "AC-4 mono ASF requires frame rate index 13";
    if (rate_ && frame.sample_rate != rate_) return "AC-4 sample rate changed";
    if (frame.bitstream_version > 1 || info.programs.size() != 1)
        return "expected one AC-4 Part 1 presentation";
    const auto& program = info.programs.front();
    if (program.version || program.groups.size() != 1 || program.rate_factor != 1)
        return "expected one full-rate AC-4 Part 1 substream";
    if (program.md_compat == 5 || program.md_compat == 6)
        return "reserved AC-4 Part 1 compatibility level";
    // Part 1 presentations create one inline audio descriptor per group.
    const auto& audio = info.groups[program.groups.front()].audio.front();
    const auto& sub = info.substreams[*audio.substream_index];
    // For one full-rate Part 1 audio substream the global flag describes
    // exactly this I-frame flag (§4.3.3.2.7).
    if (frame.iframe_global != (audio.independent_mask != 0)) return "conflicting AC-4 I-frame flags";
    // Tables 16 and 66. Even with all optional fields absent, the basic
    // and extended flags, tools length and payload flags occupy three bytes.
    const auto audio_end = *sub.audio_offset + *sub.audio_bytes;
    if (sub.byte_offset + sub.byte_count - audio_end < 3) return "truncated AC-4 metadata";
    const auto sequence = frame.sequence_counter;
    const bool start = !rate_ || !sequence;
    if (start && !audio.independent_mask) return "expected an independent AC-4 start frame";
    if (!start && sequence_ && sequence != sequence_ % 1020 + 1) return "missing AC-4 transmission frame";
    auto spectrum = decode_mono_asf(frame, audio, bytes.subspan(*sub.audio_offset, *sub.audio_bytes));
    if (!spectrum.error.empty()) return spectrum.error;

    // The right half of the previous block belongs to this output.
    // A splice starts a new overlap history, unlike a normal I-frame.
    if (start && rate_) transform_.reset();
    if (!transform_.process(spectrum.lines, output)) return "unexpected AC-4 transform length";
    rate_ = frame.sample_rate;
    sequence_ = sequence;
    return {};
}

} // namespace ooa::ac4

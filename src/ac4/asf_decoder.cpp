// SPDX-License-Identifier: Apache-2.0
#include "asf_decoder.hpp"
#include "asf.hpp"

#include <utility>

namespace ooa::ac4 {

AsfDecoder::Result AsfDecoder::decode(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                      bool multichannel, bool seven_channel) {
    const auto& frame = info.frame;
    if (rate_ && (rate_ != frame.sample_rate || index_ != frame.frame_rate_index))
        return {"unsupported AC-4 sample rate or frame rate change"};
    if (frame.bitstream_version > 1 || info.programs.size() != 1)
        return {"unsupported AC-4 presentation layout (requires one Part 1 presentation)"};
    const auto& program = info.programs.front();
    if (program.version || program.groups.size() != 1 || program.rate_factor != 1)
        return {"unsupported AC-4 substream layout (requires one full-rate Part 1 substream)"};
    if (program.md_compat == 5 || program.md_compat == 6)
        return {"reserved AC-4 Part 1 compatibility level"};
    // Part 1 presentations create one inline audio descriptor per group.
    const auto& group = info.groups[program.groups.front()];
    const auto& audio = group.audio.front();
    const unsigned count = audio.channel_count;
    const unsigned mode = *audio.channel_mode;
    // Tables 86 and 88. Levels 2 and 3 allow more than six signals only
    // across substreams. The main substream is still limited to 5.1.
    if (mode == 2) return {"unsupported standalone AC-4 3.0 presentation"};
    if (count > 2 && program.md_compat == 0) return {"AC-4 channel count exceeds md_compat level 0"};
    if (count > 6 && program.md_compat < 4) return {"AC-4 main configuration exceeds md_compat level"};
    if (count > 2 && !multichannel) return {"unsupported AC-4 multichannel output without opt-in"};
    if (count > 6 && !seven_channel) return {"unsupported AC-4 7.X output without opt-in"};
    if (rate_ && mode != mode_) return {"unsupported AC-4 channel layout change"};
    const auto& sub = info.substreams[*audio.substream_index];
    // For one full-rate Part 1 audio substream the global flag describes
    // exactly this I-frame flag (§4.3.3.2.7).
    if (frame.iframe_global != (audio.independent_mask != 0)) return {"conflicting AC-4 I-frame flags"};
    const auto sequence = frame.sequence_counter;
    const bool start = !rate_ || !sequence;
    if (start && !audio.independent_mask) return {"expected an independent AC-4 start frame"};
    if (!start && sequence_ && sequence != sequence_ % 1020 + 1) return {"missing AC-4 transmission frame"};
    const auto spectrum = decode_asf(frame, audio, bytes.subspan(*sub.audio_offset, *sub.audio_bytes));
    if (!spectrum.error.empty()) return {spectrum.error};

    const auto audio_end = *sub.audio_offset + *sub.audio_bytes;
    const auto metadata = bytes.subspan(audio_end, sub.byte_offset + sub.byte_count - audio_end);
    const auto n = spectrum.lines[0].size();
    InputMetadata attributes;
    try {
        attributes = read_metadata(metadata, audio, group.content_classifier, static_cast<unsigned>(n),
                                   frame.iframe_global, config_);
    } catch (std::string_view error) {
        return {error};
    }
    if (!rate_) {
        rate_ = frame.sample_rate;
        index_ = frame.frame_rate_index;
        mode_ = mode;
        transforms_.reserve(count);
        for (unsigned ch = 0; ch < count; ++ch) transforms_.emplace_back(n);
        if (index_ != 13) resampler_.emplace(index_, count);
    }

    // The right half of the previous block belongs to this output.
    // A splice starts a new overlap history, unlike a normal I-frame.
    std::vector<float> block(n * count), plane(count > 1 ? n : 0);
    for (unsigned ch = 0; ch < count; ++ch) {
        auto& transform = transforms_[ch];
        if (!sequence) transform.reset();
        auto lines = std::span(spectrum.lines[ch]);
        auto output = std::span(count == 1 ? block : plane);
        for (const auto length : spectrum.block_lengths[ch]) {
            if (!transform.process(lines.first(length), output.first(length)))
                return {"unexpected AC-4 transform length"};
            lines = lines.subspan(length);
            output = output.subspan(length);
        }
        if (count > 1)
            for (std::size_t i = 0; i < n; ++i) block[i * count + ch] = plane[i];
    }
    sequence_ = sequence;
    if (resampler_) block = resampler_->push(block, clock_.advance(frame), sequence == 0);
    return {{}, std::move(block), attributes};
}

std::vector<float> AsfDecoder::finish() {
    return resampler_ ? resampler_->finish() : std::vector<float>{};
}

} // namespace ooa::ac4

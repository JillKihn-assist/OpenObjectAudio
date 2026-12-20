// SPDX-License-Identifier: Apache-2.0
#include "asf_decoder.hpp"
#include "asf.hpp"

#include <utility>

namespace ooa::ac4 {

AsfDecoder::Result AsfDecoder::decode(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                      bool multichannel, bool seven_channel) {
    const auto& frame = info.frame;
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
    // For one full-rate Part 1 audio substream the global flag describes
    // exactly this I-frame flag (§4.3.3.2.7).
    if (frame.iframe_global != (audio.independent_mask != 0)) return {"conflicting AC-4 I-frame flags"};
    return decode_audio(info, group, bytes, false);
}

AsfDecoder::Result AsfDecoder::decode_objects(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                             bool bind_oamd) {
    if (info.frame.bitstream_version != 2 || info.programs.size() != 1)
        return {"unsupported AC-4 object presentation layout"};
    const auto& program = info.programs.front();
    if (program.version != 1 || !program.enabled || program.alternative || program.groups.size() != 1 ||
        program.rate_factor != 1 || program.rate_fraction != 1)
        return {"unsupported AC-4 object presentation (requires one full-rate group)"};
    const auto& group = info.groups[program.groups.front()];
    if (group.audio.size() != 1 || !group.audio.front().substream_index || !group.audio.front().dynamic_objects)
        return {"unsupported AC-4 object coding (requires one local direct dynamic substream)"};
    // Part 2 table 55. Level 0 excludes object audio. Levels 1–3 and 7
    // all accommodate one direct substream of up to five fullband signals.
    if (program.md_compat == 0 || (program.md_compat >= 4 && program.md_compat < 7))
        return {"invalid AC-4 object presentation compatibility level"};
    // Part 2 §4.5.2. The presentation, object audio and OAMD each
    // carry their own dependency flag.
    if (info.frame.iframe_global && (!group.audio.front().independent_mask || !program.independent))
        return {"conflicting AC-4 I-frame flags"};
    if (bind_oamd && !group.oamd_substream)
        return {.error = "unsupported AC-4 object binding without an OAMD substream", .oamd_error = true};
    if (bind_oamd && info.frame.iframe_global && !group.oamd_independent)
        return {.error = "conflicting AC-4 OAMD I-frame flags", .oamd_error = true};
    return decode_audio(info, group, bytes, bind_oamd);
}

AsfDecoder::Result AsfDecoder::decode_audio(const Ac4Inspection& info, const Ac4Group& group,
                                            std::span<const std::uint8_t> bytes, bool bind_oamd) {
    const auto& frame = info.frame;
    const auto& audio = group.audio.front();
    const auto count = audio.channel_mode ? audio.channel_count : audio.object_count;
    const auto mode = audio.channel_mode.value_or(UINT32_MAX);
    if (rate_ && (rate_ != frame.sample_rate || index_ != frame.frame_rate_index))
        return {"unsupported AC-4 sample rate or frame rate change"};
    if (rate_ && (mode != mode_ || count != channels())) return {"unsupported AC-4 output layout change"};
    const auto& sub = info.substreams[*audio.substream_index];
    const auto sequence = frame.sequence_counter;
    const bool start = !rate_ || !sequence;
    if (start && !frame.iframe_global) return {"expected an independent AC-4 start frame"};
    if (!start && sequence_ && sequence != sequence_ % 1020 + 1) return {"missing AC-4 transmission frame"};
    const auto spectrum = decode_asf(frame, audio, bytes.subspan(*sub.audio_offset, *sub.audio_bytes));
    if (!spectrum.error.empty()) return {spectrum.error};

    const auto audio_end = *sub.audio_offset + *sub.audio_bytes;
    const auto metadata = bytes.subspan(audio_end, sub.byte_offset + sub.byte_count - audio_end);
    const auto n = spectrum.lines[0].size();
    Result result;
    try {
        if (audio.channel_mode) {
            result.input = read_metadata(metadata, audio, group.content_classifier, static_cast<unsigned>(n),
                                         sub.size_present, config_);
        } else {
            const auto& program = info.programs.front();
            const auto& pres = info.substreams[*program.presentation_substream];
            result.input = read_object_metadata(bytes.subspan(pres.byte_offset, pres.byte_count), metadata,
                                                program.independent, audio.independent_mask != 0, config_);
        }
    } catch (std::string_view error) {
        return {error};
    }
    const auto interval = clock_.advance(frame);
    if (bind_oamd) {
        const auto& oamd = info.substreams[*group.oamd_substream];
        try {
            result.updates = oamd_.decode(bytes.subspan(oamd.byte_offset, oamd.byte_count), count,
                                          group.oamd_independent, interval.samples, frame.iframe_global);
        } catch (std::string_view error) {
            return {.error = error, .oamd_error = true};
        }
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
    result.pcm = resampler_ ? resampler_->push(block, interval, sequence == 0) : std::move(block);
    return result;
}

std::vector<float> AsfDecoder::finish() {
    return resampler_ ? resampler_->finish() : std::vector<float>{};
}

} // namespace ooa::ac4

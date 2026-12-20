// SPDX-License-Identifier: Apache-2.0
#include "asf_decoder.hpp"
#include "asf.hpp"
#include "fields.hpp"

#include <utility>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

// Part 1 Tables 66–69. Locate the tools region without interpreting its
// gain curves. Only the current substream's remaining bytes are visible.
struct Metadata {
    BitReader bits;

    unsigned read(unsigned width = 1) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated AC-4 metadata"sv;
        return static_cast<unsigned>(value);
    }

    void optional(unsigned width) {
        if (read()) (void)read(width);
    }

    unsigned variable(unsigned width) {
        unsigned value;
        if (!variable_bits(bits, width, 0, value)) throw "invalid AC-4 metadata extension"sv;
        return value;
    }

    void skip(std::uint64_t length) {
        if (length > bits.remaining_bits()) throw "AC-4 metadata exceeds substream"sv;
        (void)bits.skip(static_cast<std::size_t>(length));
    }

    void loudness() {
        if (read(2) == 3) (void)read(4);
        if (read(4)) {
            optional(3);
            (void)read();
        }
        optional(11); // Relative gate.
        optional(14); // Speech gate and type.
        for (unsigned i = 0; i < 4; ++i) optional(11); // Short-term and true peaks.
        if (read()) {
            while (!read()) {} // Programme boundary distance.
            (void)read();
            optional(11);
        }
        optional(13); // Loudness range and practice.
        optional(11);
        optional(11);
        if (read()) {
            std::uint64_t length = read(5);
            if (length == 31) length += variable(4);
            skip(length);
        }
    }

    double input_level(unsigned channels, std::optional<unsigned> classifier) {
        const auto dialnorm = read(7);
        if (read()) {
            if (read()) loudness();
            if (channels == 2) optional(5); // Previous downmix.
            optional(1); // DC blocking.
        }
        // The single-substream profile has no multi-group configuration.
        // Only the content classifier can signal associated audio or dialogue.
        if (classifier == 2 || classifier == 3 || classifier == 5) {
            for (unsigned i = 0; i < 3; ++i) optional(8);
            if (channels == 1) (void)read(8); // pan_associated
        }
        if (classifier == 4) {
            optional(2);
            optional(channels == 1 ? 8 : 18);
        }
        if (read())
            for (unsigned i = 0; i < channels; ++i) optional(1);
        optional(4); // Event probability.
        std::uint64_t tools = read(7);
        if (read()) tools += std::uint64_t{variable(3)} << 7;
        if (tools < 2) throw "missing AC-4 DRC or dialogue enhancement flag"sv;
        skip(tools);
        (void)read(); // b_emdf_payloads_substream
        return -0.25 * dialnorm;
    }
};
} // namespace

AsfDecoder::Result AsfDecoder::decode(const Ac4Inspection& info, std::span<const std::uint8_t> bytes) {
    const auto& frame = info.frame;
    if (rate_ && (rate_ != frame.sample_rate || index_ != frame.frame_rate_index))
        return {"AC-4 sample rate or frame rate changed"};
    if (frame.bitstream_version > 1 || info.programs.size() != 1)
        return {"expected one AC-4 Part 1 presentation"};
    const auto& program = info.programs.front();
    if (program.version || program.groups.size() != 1 || program.rate_factor != 1)
        return {"expected one full-rate AC-4 Part 1 substream"};
    if (program.md_compat == 5 || program.md_compat == 6)
        return {"reserved AC-4 Part 1 compatibility level"};
    // Part 1 presentations create one inline audio descriptor per group.
    const auto& group = info.groups[program.groups.front()];
    const auto& audio = group.audio.front();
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

    const unsigned count = audio.channel_count;
    const auto audio_end = *sub.audio_offset + *sub.audio_bytes;
    const auto metadata = bytes.subspan(audio_end, sub.byte_offset + sub.byte_count - audio_end);
    double level;
    try {
        level = Metadata{BitReader(metadata)}.input_level(count, group.content_classifier);
    } catch (std::string_view error) {
        return {error};
    }
    const auto n = spectrum.lines[0].size();
    if (!rate_) {
        rate_ = frame.sample_rate;
        index_ = frame.frame_rate_index;
        transforms_.reserve(count);
        for (unsigned ch = 0; ch < count; ++ch) transforms_.emplace_back(n);
        if (index_ != 13) resampler_.emplace(index_, count);
    } else if (count != channels()) {
        return {"AC-4 channel layout changed"};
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
    return {{}, std::move(block), level};
}

std::vector<float> AsfDecoder::finish() {
    return resampler_ ? resampler_->finish() : std::vector<float>{};
}

} // namespace ooa::ac4

// SPDX-License-Identifier: Apache-2.0
#include "asf_decoder.hpp"
#include "asf.hpp"
#include "pcm.hpp"

#include <utility>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

// A core-only decode skips the upmix using audio_size. Check that the
// mandatory control header and shortest remaining fields fit before
// the audio metadata. The Huffman data belongs to full decoding.
void check_ajoc_header(BitReader tail, unsigned objects) {
    std::uint64_t decorrelators, points;
    if (!tail.read(3, decorrelators) || !tail.skip(decorrelators + objects) || !tail.read(2, points))
        throw "truncated AC-4 A-JOC control header"sv;
    if (points > 2) throw "invalid AC-4 A-JOC point count"sv;
    // Data point positions and ramps, b_nodt, two DE flags, and at
    // least b_umx_timing with b_derive_timing_from_dmx.
    if (tail.remaining_bits() < points * 11 + 5) throw "truncated AC-4 A-JOC control data"sv;
}

#ifdef OOA_HAVE_AC4_AJOC
// Part 2 §§6.2.3.5, 6.3.6.6. Even before gain processing the number of
// main dialogue objects determines the size of a dependent frame.
unsigned dialogue_data(BitReader& bits, bool independent, unsigned objects, unsigned inputs, unsigned previous) {
    const auto read = [&](unsigned width = 1) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated AC-4 A-JOC dialogue data"sv;
        return static_cast<unsigned>(value);
    };
    const bool configured = read();
    const bool keep = read();
    unsigned count = independent ? 0 : previous;
    if (configured) {
        (void)read(2); // de_max_gain
        count = 0;
        for (unsigned i = 0; i < objects; ++i) count += read();
    }
    if (independent || configured || !keep) {
        // Table 82. Each downmix coefficient is coded as
        // 0, 1111 or a five-bit word starting with 100..1110.
        for (unsigned i = 0; i < count * inputs; ++i)
            if (read() && read(3) != 7) (void)read();
    }
    return count;
}
#endif
} // namespace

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
    return decode_audio(info, group, bytes, Output::channels);
}

AsfDecoder::Result AsfDecoder::decode_objects(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                             bool bind_oamd, bool direct_qmf) {
    if (direct_qmf) {
#ifdef OOA_HAVE_AC4_AJOC
        return decode_part2(info, bytes, bind_oamd ? Output::bound_qmf : Output::signals_qmf);
#else
        return {"unsupported AC-4 direct object QMF output"};
#endif
    }
    return decode_part2(info, bytes, bind_oamd ? Output::bound : Output::signals);
}

AsfDecoder::Result AsfDecoder::decode_ajoc_core(const Ac4Inspection& info, std::span<const std::uint8_t> bytes) {
    return decode_part2(info, bytes, Output::ajoc_core);
}

#ifdef OOA_HAVE_AC4_AJOC
AsfDecoder::Result AsfDecoder::decode_ajoc_adaptive_core(const Ac4Inspection& info,
                                                         std::span<const std::uint8_t> bytes, bool qin_order) {
    return decode_part2(info, bytes, Output::ajoc_core, true, qin_order);
}

AsfDecoder::Result AsfDecoder::decode_ajoc_objects(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                                   bool allow_wet, bool adaptive) {
    return decode_part2(info, bytes, allow_wet ? Output::ajoc_wet : Output::ajoc_objects, adaptive);
}
#endif

AsfDecoder::Result AsfDecoder::decode_part2(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                                           Output output, bool adaptive, bool qin_order) {
    if (info.frame.bitstream_version != 2 || info.programs.size() != 1)
        return {"unsupported AC-4 object presentation layout"};
    const auto& program = info.programs.front();
    if (program.version != 1 || !program.enabled || program.alternative || program.groups.size() != 1 ||
        program.rate_factor != 1 || program.rate_fraction != 1)
        return {"unsupported AC-4 object presentation (requires one full-rate group)"};
    const auto& group = info.groups[program.groups.front()];
    if (group.audio.size() != 1 || !group.audio.front().substream_index)
        return {"unsupported AC-4 object coding (requires one local audio substream)"};
    const auto& audio = group.audio.front();
    const bool ajoc = output == Output::ajoc_core || reconstructs(output);
    if (adaptive) {
        if (!audio.ajoc || audio.ajoc_static_downmix)
            return {"unsupported AC-4 coding (requires adaptive A-JOC downmix)"};
        if (!audio.ajoc_downmix_dynamic_only)
            return {"unsupported AC-4 A-JOC downmix assignment"};
        // Part 2 §5.7.2.1 explicitly rotates only the matrix inputs.
        // Above three signals the two possible metadata orders diverge.
        if (output == Output::ajoc_core && !qin_order && audio.ajoc_downmix_count - audio.lfe > 3)
            return {"unsupported AC-4 adaptive Core signal order without Qin opt-in"};
    } else if (ajoc && !audio.ajoc_static_downmix) {
        return {"unsupported AC-4 coding (requires static A-JOC downmix)"};
    }
    if (!ajoc && !audio.dynamic_objects)
        return {"unsupported AC-4 object coding (requires direct dynamic objects)"};
    // Part 2 table 55 excludes the separately coded LFE from both limits.
    if (program.md_compat == 0 || (program.md_compat >= 4 && program.md_compat < 7))
        return {"invalid AC-4 object presentation compatibility level"};
    if (ajoc && program.md_compat != 7) {
        constexpr unsigned tracks[]{0, 6, 8, 10};
        if (adaptive && audio.ajoc_downmix_count - audio.lfe > tracks[*program.md_compat])
            return {"AC-4 A-JOC downmix exceeds md_compat level"};
        if (audio.object_count - audio.lfe > (program.md_compat == 3 ? 17u : 15u))
            return {"AC-4 A-JOC reconstructed objects exceed md_compat level"};
    }
    if (reconstructs(output)) {
        if ((!adaptive && audio.lfe && output != Output::ajoc_wet) || !audio.ajoc_dynamic_only ||
            audio.object_count > max_ajoc_objects + audio.lfe)
            return {"unsupported AC-4 A-JOC reconstruction profile"};
    }
    const bool binds_ajoc = adaptive || reconstructs(output);
    if (binds_ajoc && audio.ajoc_oamd_extension)
        return {.error = "unsupported AC-4 A-JOC common OAMD extension", .oamd_error = true};
    // Part 2 §4.5.2. The presentation, object audio and OAMD each
    // carry their own dependency flag.
    if (info.frame.iframe_global && (!audio.independent_mask || !program.independent))
        return {"conflicting AC-4 I-frame flags"};
    if (binds_direct(output) && !group.oamd_substream)
        return {.error = "unsupported AC-4 object binding without an OAMD substream", .oamd_error = true};
    if ((binds_direct(output) || binds_ajoc) && group.oamd_substream &&
        info.frame.iframe_global && !group.oamd_independent)
        return {.error = "conflicting AC-4 OAMD I-frame flags", .oamd_error = true};
    return decode_audio(info, group, bytes, output);
}

AsfDecoder::Result AsfDecoder::decode_audio(const Ac4Inspection& info, const Ac4Group& group,
                                            std::span<const std::uint8_t> bytes, Output output) {
    const auto& frame = info.frame;
    const auto& audio = group.audio.front();
    const auto count = audio.ajoc ? audio.ajoc_downmix_count :
                       audio.channel_mode ? audio.channel_count : audio.object_count;
    const bool adaptive = audio.ajoc && !audio.ajoc_static_downmix;
    const bool qmf_output = adaptive || reconstructs(output) ||
                            output == Output::signals_qmf || output == Output::bound_qmf;
    const auto mode = output == Output::ajoc_core && !adaptive ? (audio.lfe ? 4u : 3u) :
                      qmf_output && audio.lfe ? object_lfe_first : audio.channel_mode.value_or(UINT32_MAX);
    if (rate_ && (rate_ != frame.sample_rate || index_ != frame.frame_rate_index))
        return {"unsupported AC-4 sample rate or frame rate change"};
    if (rate_ && (mode != mode_ || count != transforms_.size() || audio.object_count != objects_))
        return {"unsupported AC-4 output layout change"};
    const auto& sub = info.substreams[*audio.substream_index];
    const auto sequence = frame.sequence_counter;
    const bool start = !rate_ || !sequence;
    if (start && !frame.iframe_global) return {"expected an independent AC-4 start frame"};
    if (!start && sequence_ && sequence != sequence_ % 1020 + 1) return {"missing AC-4 transmission frame"};
    const auto payload = bytes.subspan(*sub.audio_offset, *sub.audio_bytes);
    const auto spectrum = decode_asf(frame, audio, payload);
    if (!spectrum.error.empty()) return {spectrum.error};

    const auto audio_end = *sub.audio_offset + *sub.audio_bytes;
    const auto metadata = bytes.subspan(audio_end, sub.byte_offset + sub.byte_count - audio_end);
    const auto n = spectrum.lines[0].size();
    Result result;
    const auto interval = clock_.advance(frame);
    const auto oamd_payload = [&] {
        const auto& oamd = info.substreams[*group.oamd_substream];
        return bytes.subspan(oamd.byte_offset, oamd.byte_count);
    };
    BitReader tail(payload);
    if (audio.ajoc) (void)tail.skip(spectrum.consumed_bits);
#ifdef OOA_HAVE_AC4_AJOC
    const auto inputs = count - audio.lfe;
    const bool independent = audio.independent_mask != 0;
    AjocFrame control{};
    OamdSchedule downmix;
    std::optional<OamdSchedule> group_timing;
    try {
        if ((adaptive || reconstructs(output)) && group.oamd_substream)
            group_timing = read_ajoc_group_timing(oamd_payload(), interval.samples, frame.iframe_global);
        if (adaptive) {
            auto updates = downmix_oamd_.decode_downmix(tail, count, independent, interval.samples,
                                                        frame.iframe_global, audio.lfe, downmix, group_timing);
            if (output == Output::ajoc_core) result.updates = std::move(updates);
        }
    } catch (std::string_view error) {
        return {.error = error, .oamd_error = true};
    }
#endif
    try {
        if (output == Output::ajoc_core) check_ajoc_header(tail, audio.object_count - audio.lfe);
#ifdef OOA_HAVE_AC4_AJOC
        if (reconstructs(output)) {
            if (start) matrix_ = {};
            else if (independent) matrix_.reset_prediction();
            // Part 2 §6.2.3.4 excludes LFE from both matrices and dialogue
            // flags, then restores it as the first OAMD signal.
            const auto fullband = audio.object_count - audio.lfe;
            control = read_ajoc_matrix(tail, fullband, matrix_, output == Output::ajoc_wet,
                                       static_cast<unsigned>(n / 64), inputs);
            result.decorrelators = control.layout.count;
            dialogue_objects_ = dialogue_data(tail, independent, fullband, inputs, dialogue_objects_);
        }
#endif
        if (audio.channel_mode) {
            result.input = read_metadata(metadata, audio, group.content_classifier, static_cast<unsigned>(n),
                                         sub.size_present, config_);
        } else {
            const auto& program = info.programs.front();
            const auto& pres = info.substreams[*program.presentation_substream];
            result.input = read_object_metadata(bytes.subspan(pres.byte_offset, pres.byte_count), metadata,
                                                program.independent, audio, config_);
        }
    } catch (std::string_view error) {
        return {error};
    }
    if (binds_direct(output)) {
        try {
            result.updates = oamd_.decode(oamd_payload(), count, group.oamd_independent,
                                          interval.samples, frame.iframe_global);
        } catch (std::string_view error) {
            return {.error = error, .oamd_error = true};
        }
    }
#ifdef OOA_HAVE_AC4_AJOC
    if (reconstructs(output)) {
        try {
            result.updates = oamd_.decode_upmix(tail, audio.object_count, independent, interval.samples,
                                                frame.iframe_global, audio.lfe, adaptive ? &downmix : nullptr,
                                                group_timing);
        } catch (std::string_view error) {
            return {.error = error, .oamd_error = true};
        }
    }
    if (qmf_output && start) {
        if (qmf_) close_segment();
        const auto upmix = reconstructs(output) ? std::optional{audio.object_count - audio.lfe} : std::nullopt;
        qmf_.emplace(upmix, audio.lfe, frame.frame_rate_index, inputs);
        lookahead_ = qmf_->lookahead();
    }
#endif
    if (!rate_) {
        rate_ = frame.sample_rate;
        index_ = frame.frame_rate_index;
        mode_ = mode;
        objects_ = audio.object_count;
        channels_ = reconstructs(output) ? objects_ : count;
        transforms_.reserve(count);
        for (unsigned ch = 0; ch < count; ++ch) transforms_.emplace_back(n);
        if (!qmf_output && index_ != 13) {
            resampler_.emplace(index_, count);
            lookahead_ = 1;
        }
    }

    // The right half of the previous block belongs to this output.
    // A splice starts a new overlap history, unlike a normal I-frame.
    std::vector<float> block(n * count), plane(count > 1 ? n : 0);
    for (unsigned ch = 0; ch < count; ++ch) {
        auto& transform = transforms_[ch];
        if (!sequence) transform.reset();
        auto lines = std::span(spectrum.lines[ch]);
        auto samples = std::span(count == 1 ? block : plane);
        for (const auto length : spectrum.block_lengths[ch]) {
            if (!transform.process(lines.first(length), samples.first(length)))
                return {"unexpected AC-4 transform length"};
            lines = lines.subspan(length);
            samples = samples.subspan(length);
        }
        if (count > 1)
            for (std::size_t i = 0; i < n; ++i) block[i * count + ch] = plane[i];
    }
    sequence_ = sequence;
#ifdef OOA_HAVE_AC4_AJOC
    if (qmf_output) {
        result.pcm = qmf_->push(block, std::move(control), interval);
        if (result.pcm.empty()) result.pcm = take_closing();
        return result;
    }
#endif
    result.pcm = resampler_ ? resampler_->push(block, interval, sequence == 0) : std::move(block);
    return result;
}

#ifdef OOA_HAVE_AC4_AJOC
void AsfDecoder::close_segment() {
    // Complete the final IMDCT right window once. Further QMF hops
    // see silence, with the old matrix, filter and SRC histories.
    const auto n = internal_samples(index_);
    const auto count = transforms_.size();
    std::vector<double> silence(n);
    std::vector<float> plane(n), tail(n * count);
    try {
        for (std::size_t ch = 0; ch < count; ++ch) {
            (void)transforms_[ch].process(silence, plane);
            for (unsigned i = 0; i < n; ++i) tail[i * count + ch] = plane[i];
        }
        for (auto pcm = qmf_->finish(tail); !pcm.empty(); pcm = qmf_->finish())
            closing_.push_back(std::move(pcm));
    } catch (const PcmOverflow& error) {
        // The closing transform belongs to the last input. A QMF or
        // SRC failure instead belongs to the interval being delivered.
        auto preceding = static_cast<unsigned>(closing_.size());
        if (error.origin == PcmOverflow::synthesis) preceding += qmf_->pending_count() - 1;
        throw PcmOverflow{PcmOverflow::filter, preceding};
    }
    qmf_.reset();
}

std::vector<float> AsfDecoder::take_closing() {
    if (closing_.empty()) return {};
    auto pcm = std::move(closing_.front());
    closing_.erase(closing_.begin());
    return pcm;
}
#endif

std::vector<float> AsfDecoder::finish() {
#ifdef OOA_HAVE_AC4_AJOC
    if (qmf_) close_segment();
    if (!closing_.empty()) return take_closing();
#endif
    return resampler_ ? resampler_->finish() : std::vector<float>{};
}

} // namespace ooa::ac4

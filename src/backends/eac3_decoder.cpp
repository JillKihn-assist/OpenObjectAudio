// SPDX-License-Identifier: Apache-2.0
#include "eac3_source.hpp"
#include "eac3_window.hpp"
#ifdef OOA_EAC3_NATIVE
#include "native_eac3.hpp"
#else
#include "ffmpeg_pcm.hpp"
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <limits>
#include <utility>

namespace ooa {
using namespace eac3;
namespace {
SurroundReference surround_reference(std::uint16_t map) noexcept {
    // Ls/Rs are the side positions only in a complete seven-channel
    // horizontal layer (TS 102 366 Annex I, BS.2051 system I).
    constexpr auto overhead_and_lfe = 0x0080 | 0x0010 | 0x0008 | 0x0004 | 0x0002 | 0x0001;
    return (map & ~overhead_and_lfe) == 0xfa00 ?
           SurroundReference::side_pair : SurroundReference::as_labelled;
}

void identify_containers(const NativeBlob& blob, Eac3DecodedRegion& region) {
    // Each container has a byte length, relative to the start of this field.
    std::size_t pos = 0;
    while (blob.bit_count - pos >= 16 && blob.bytes[pos / 8] == 0x58 && blob.bytes[pos / 8 + 1] == 0x38) {
        const auto parsed = parse_emdf(blob.bytes, pos, blob.bit_count - pos);
        if (parsed.error != EmdfError::none) {
            const auto status = parsed.error == EmdfError::unsupported_version ?
                                Status::unsupported_emdf_version : Status::corrupt_emdf;
            fail(status, Stage::metadata, blob.source_byte_offset, static_cast<int>(parsed.error),
                 blob.source_bit_offset + parsed.error_bit);
        }
        region.container_starts.push_back(pos);
        pos = parsed.next_bit;
    }
}

constexpr std::size_t max_dependents = 1 << 3;

struct SelectedTimeGroup {
    std::size_t byte_offset{};
    std::array<SelectedFrame, 1 + max_dependents> frames;
    std::size_t frame_count{};

    std::span<const SelectedFrame> inputs() const noexcept {
        return std::span(frames).first(frame_count);
    }
};


// TS 102 366 §7.7. A signed exponent precedes the fraction of a 1.f mantissa.
float range_gain(std::uint8_t word, unsigned fraction_bits) noexcept {
    const auto exponent = static_cast<std::int8_t>(word) >> fraction_bits;
    const auto scale = 1U << fraction_bits;
    return std::ldexp(1.f + static_cast<float>(word % scale) / scale, exponent);
}

using Gains = std::array<float, 7>; // Previous block, then up to six blocks in this frame.

Gains block_gains(const Eac3DecoderOptions& options, const eac3::Header& h, unsigned programme,
                  const eac3::Header& owner, const eac3::Regions& region, std::optional<float> previous) {
    const auto dialnorm = h.dialnorm[programme] ? h.dialnorm[programme] : 31;
    const float level = options.target_level ?
        std::exp2(static_cast<float>(options.target_level + dialnorm) / 6.f) : 1.f;
    const auto heavy = owner.compr[programme];
    const float scale = static_cast<float>(options.drc_scale);
    float gain = 1.f;
    Gains gains{};
    for (int i = 0; i < h.num_blocks; ++i) {
        if (options.heavy_compr && heavy) {
            gain = range_gain(*heavy, 4);
        } else if (const auto word = region.dynrng[i][programme]; word && scale != 0.f) {
            const float range = range_gain(*word, 5);
            gain = range < 1.f && scale > 1.f ? range : std::pow(range, scale);
        }
        gains[i + 1] = gain * level;
    }
    gains[0] = previous.value_or(gains[1]);
    return gains;
}

// TS 102 366 §7.9.4. The KBD window (alpha 5) pairs output samples n and
// 255-n in a rotation of the preceding and current inverse transforms.
// Undo that rotation to apply each block's own gain across their overlap.
void apply_gains(std::span<float> samples, const Gains& gains) {
    for (std::size_t block = 0; block * 256 < samples.size(); ++block) {
        auto segment = samples.subspan(block * 256, 256);
        const auto previous = gains[block], current = gains[block + 1];
        if (previous == current) {
            if (current != 1.f)
                for (auto& sample : segment) sample *= current;
            continue;
        }
        const auto& window = eac3::kbd_window();
        for (std::size_t n = 0; n < 128; ++n) {
            const auto m = 255 - n;
            const auto a = window[n], b = window[m];
            const auto tail = previous * (b * segment[n] + a * segment[m]);
            const auto head = current * (b * segment[m] - a * segment[n]);
            segment[n] = static_cast<float>(b * tail - a * head);
            segment[m] = static_cast<float>(a * tail + b * head);
        }
    }
}

} // namespace

EmdfContainer DecodedBaseFrame::container(std::size_t region, std::size_t index) const {
    const auto& blob = scene->data().blobs.at(region);
    const auto pos = regions.at(region).container_starts.at(index);
    return parse_emdf(blob.bytes, pos, blob.bit_count - pos).container;
}

struct Eac3Decoder::Impl {
    Eac3DecoderOptions options;
    std::uint64_t epoch{};
    std::int64_t next_sample{};
    bool failed{};
    struct Source {
#ifdef OOA_EAC3_NATIVE
        std::unique_ptr<eac3::NativePcm> pcm;
#else
        std::unique_ptr<eac3::FfmpegPcm> pcm;
#endif
        std::array<std::optional<float>, 2> previous_gain;
    };
    std::array<Source, 1 + max_dependents> sources{};

    struct DependentChannels {
        int acmod;
        bool lfe;
        std::uint16_t map; // Effective coded identities, including implicit mappings.
        bool operator==(const DependentChannels&) const = default;
    };
    struct StreamConfig {
        Eac3StreamType primary_type;
        std::uint32_t sample_rate;
        std::uint8_t acmod;
        bool lfe;
        std::array<std::optional<DependentChannels>, max_dependents> dependents;
        bool operator==(const StreamConfig&) const = default;
    };
    std::optional<StreamConfig> format;

    void close() noexcept {
        sources = {};
        format.reset();
    }

    void open(std::span<const SelectedFrame> inputs, std::uint64_t origin) {
        const auto first = origin + inputs.front().byte_offset;
        if (!(options.drc_scale >= 0 && options.drc_scale <= 6) ||
            options.target_level < -31 || options.target_level > 0)
            fail(Status::backend_error, Stage::configure, first, -ERANGE);
        for (std::size_t i = 0; i < inputs.size(); ++i) {
#ifdef OOA_EAC3_NATIVE
            sources[i].pcm = std::make_unique<eac3::NativePcm>();
#else
            auto& pcm = sources[i].pcm;
            pcm = std::make_unique<eac3::FfmpegPcm>();
            pcm->open(options.cons_noisegen, origin + inputs[i].byte_offset);
#endif
        }
    }

    StreamConfig inspect_config(std::span<const SelectedFrame> inputs, std::uint64_t origin) const {
        const auto& primary = inputs.front();
        const auto& h = primary.header;
        StreamConfig config{h.stream_type, static_cast<std::uint32_t>(h.sample_rate),
                            static_cast<std::uint8_t>(h.acmod), h.lfeon, {}};
        if (inputs.size() == 1) return config;

        const bool multiple = inputs.size() > 2;
        if (h.acmod == 0) {
            const auto issue = multiple ? Eac3SubstreamIssue::dual_mono_with_multiple_dependents :
                                          Eac3SubstreamIssue::dual_mono_with_dependent;
            const auto offset = multiple ? primary.byte_offset : inputs[1].byte_offset;
            fail(Status::unsupported_substream, Stage::input, origin + offset, static_cast<int>(issue));
        }

        std::uint16_t dependent_map = 0;
        const auto dependents = inputs.subspan(1);
        for (std::size_t id = 0; id < dependents.size(); ++id) {
            const auto& dependent = dependents[id];
            const auto dep_source = origin + dependent.byte_offset;
            const auto& parsed = dependent.header;
            if (parsed.acmod == 0 && (multiple || !parsed.channel_map_present)) {
                const auto issue = multiple ? Eac3SubstreamIssue::dual_mono_with_multiple_dependents :
                                              Eac3SubstreamIssue::dual_mono_dependent_without_channel_map;
                fail(Status::unsupported_substream, Stage::input, dep_source, static_cast<int>(issue));
            }
            if (multiple) {
                if (dependent_map & parsed.channel_map)
                    fail(Status::unsupported_substream, Stage::input, dep_source,
                         static_cast<int>(Eac3SubstreamIssue::conflicting_dependent_channels));
                dependent_map |= parsed.channel_map;
                if (eac3::mapped_channel_count(h.channel_map | dependent_map) > 16)
                    fail(Status::unsupported_substream, Stage::input, dep_source,
                         static_cast<int>(Eac3SubstreamIssue::channel_union_exceeds_limit));
            }
            config.dependents[id] = DependentChannels{parsed.acmod, parsed.lfeon, parsed.channel_map};
        }
        return config;
    }

    static void copy_regions(DecodedBaseFrame& decoded, SceneFrameData& data, const SelectedFrame& input,
                             const eac3::Regions& regions, std::uint64_t origin) {
        const auto& h = input.header;
        for (const auto& field : std::span(regions.fields).first(regions.count)) {
            const auto kind = field.block_index < 0 ? Eac3RegionKind::auxiliary : Eac3RegionKind::skip;
            NativeBlob blob;
            blob.format_namespace = h.is_eac3 ? "eac3." : "ac3.";
            blob.format_namespace += kind == Eac3RegionKind::skip ? "skipfld" : "auxdata";
            blob.access_unit = decoded.access_unit;
            blob.source_byte_offset = origin + input.byte_offset;
            blob.word_swapped = input.swapped;
            blob.source_bit_offset = field.bit_offset;
            blob.bit_count = field.bit_count;
            blob.bytes.resize((field.bit_count + 7) / 8);
            std::size_t position = 0;
            append_bits(blob.bytes.data(), position, {input.bytes, field.bit_offset, field.bit_count});
            Eac3DecodedRegion region{kind, h.stream_type, static_cast<unsigned>(h.substream_id), field.block_index, {}};
            identify_containers(blob, region);
            data.blobs.push_back(std::move(blob));
            decoded.regions.push_back(std::move(region));
        }
    }

    DecodedBaseFrame decode_group(std::span<const SelectedFrame> inputs, std::uint64_t au,
                                  std::uint64_t origin, std::int64_t start) {
        const auto source = origin + inputs.front().byte_offset;
        const auto& primary = inputs.front().header;
        const auto& owner = inputs.back().header;
        std::array<eac3::Regions, 1 + max_dependents> regions;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const auto& input = inputs[i];
            if (!eac3::valid_crc(input.bytes))
                fail(Status::corrupt_audio, Stage::send, source, invalid_audio);
#ifdef OOA_EAC3_NATIVE
            const auto status = sources[i].pcm->read(input.bytes, input.header, regions[i], options.cons_noisegen);
#else
            const auto status = sources[i].pcm->read(input, regions[i], source);
#endif
            if (status == eac3::ParseStatus::unsupported)
                fail(Status::unsupported_audio_tool, Stage::send, source, unsupported_tool);
            if (status != eac3::ParseStatus::ok)
                fail(Status::corrupt_audio, Stage::send, source, invalid_audio);
            if (inputs.size() > 2 && i > 0) {
                const bool last = i == inputs.size() - 1;
                if (input.header.compr[0].has_value() != last ||
                    (!last && std::any_of(regions[i].dynrng.begin(), regions[i].dynrng.end(),
                                          [](const auto& words) { return words[0].has_value(); })))
                    fail(Status::corrupt_audio, Stage::send, source, invalid_audio);
            }
        }

        DecodedBaseFrame decoded;
        decoded.access_unit = au;
        decoded.source_byte_offset = source;
        decoded.metadata_owner_byte_offset = origin + inputs.back().byte_offset;
        if (primary.acmod == 0) decoded.selected_dual_mono_programme = options.dual_mono_programme;
        const auto samples = static_cast<std::uint32_t>(primary.num_blocks * 256);
        struct Plane {
            SpeakerRole role;
            const float* samples;
        };
        std::array<Plane, 46> planes{}; // Signal IDs 1 through 45, including both top surrounds.
        std::uint16_t mask = 0;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            auto& slot = sources[i];
            const auto& h = inputs[i].header;
            mask |= h.channel_map;
            decoded.eac3_extension_type_a |= h.eac3_extension_type_a;
            const auto mapped = coded_channels(h.channel_map);
            std::array<Gains, 2> gains;
            for (unsigned p = 0; p < (h.acmod ? 1U : 2U); ++p) {
                gains[p] = block_gains(options, h, p, owner, regions[inputs.size() - 1], slot.previous_gain[p]);
                slot.previous_gain[p] = gains[p][h.num_blocks];
            }
            const int fbw = eac3::fullband_channels(h.acmod);
            for (int ch = 0; ch < fbw + h.lfeon; ++ch) {
                const unsigned programme = h.acmod == 0 && ch == 1;
                std::span<float> pcm(slot.pcm->plane(ch), samples);
                apply_gains(pcm, gains[programme]);
                auto channel = mapped[ch];
                if (primary.acmod == 0 && channel.role != SpeakerRole::lfe) {
                    // TS 102 366 6.8.1 routes the selected Ch1 or Ch2 into centre.
                    if (ch != (options.dual_mono_programme == Eac3DualMonoProgramme::first ? 0 : 1)) continue;
                    channel = centre;
                }
                // A dependent replaces an earlier plane at the same location.
                planes[channel.id] = {channel.role, pcm.data()};
            }
#ifdef OOA_EAC3_NATIVE
            if (h.is_eac3 && !slot.pcm->apply_transients(h, regions[i]))
                fail(Status::unsupported_audio_tool, Stage::send, source, unsupported_tool);
#endif
        }

        SceneFrameData data;
        data.info = {epoch, static_cast<std::uint32_t>(primary.sample_rate), start, samples, {}};
        DirectSpeakers bed;
        bed.surround_reference = surround_reference(mask);
        for (std::size_t i = 1; i < planes.size(); ++i) {
            const auto& plane = planes[i];
            if (!plane.samples) continue;
            bed.layout.push_back({plane.role, {}, 0});
            const auto id = static_cast<SignalId>(i);
            bed.signals.push_back(id);
            data.planes.push_back({id, {plane.samples, plane.samples + samples}});
        }
        data.elements.push_back({ElementId{1}, std::move(bed)});
        for (std::size_t i = 0; i < inputs.size(); ++i)
            copy_regions(decoded, data, inputs[i], regions[i], origin);
        auto scene = SceneFrame::create(data);
        if (!scene) fail(Status::invalid_scene, Stage::scene, source, static_cast<int>(scene.error));
        decoded.scene = std::move(scene.frame);
        return decoded;
    }
};

Eac3Decoder::Eac3Decoder(Eac3DecoderOptions options, std::uint64_t epoch,
                                     std::int64_t start_sample) : impl_(std::make_unique<Impl>()) {
    impl_->options = options;
    impl_->epoch = epoch;
    impl_->next_sample = start_sample;
}
Eac3Decoder::~Eac3Decoder() = default;

void Eac3Decoder::reset(std::uint64_t epoch, std::int64_t start_sample) noexcept {
    impl_->close();
    impl_->epoch = epoch;
    impl_->next_sample = start_sample;
    impl_->failed = false;
}

void Eac3Decoder::set_epoch(std::uint64_t epoch) noexcept {
    impl_->epoch = epoch;
}

Eac3DecodeResult Eac3Decoder::decode(std::span<const std::uint8_t> au, std::uint64_t au_id,
                                           std::uint64_t origin) {
    if (impl_->failed) return {{Status::reset_required, Stage::input, 0, origin, {}}, 0, {}};
    if (au.size() > std::numeric_limits<std::uint64_t>::max() - origin ||
        impl_->next_sample > std::numeric_limits<std::int64_t>::max() - 1536)
        return {{Status::invalid_origin, Stage::input, 0, origin, {}}, 0, {}};

    try {
        const auto inspected = inspect_eac3_access_unit(au);
        if (inspected.error != Eac3Error::none)
            fail(Status::invalid_access_unit, Stage::input, origin + inspected.byte_offset,
                 static_cast<int>(inspected.error));

        const auto selected_id = impl_->options.independent_substream_id;
        if (selected_id >= inspected.info.independent_substreams)
            fail(Status::unsupported_substream, Stage::input, origin,
                 static_cast<int>(Eac3SubstreamIssue::presentation_not_found));

        // The AU validator guarantees at most six groups and the same sequential
        // programme IDs in each. At most eight dependents belong to the preceding independent.
        std::array<SelectedTimeGroup, 6> time_groups;
        std::size_t group_count = 0;
        bool selected_owner = false;
        Eac3SyncframeReader reader(au);
        while (reader.position() < au.size()) {
            const auto input = reader.next();
            const auto& header = input.frame.header;
            if (header.stream_type != Eac3StreamType::dependent) {
                if (header.substream_id == 0) time_groups[group_count++].byte_offset = input.byte_offset;
                selected_owner = header.substream_id == selected_id;
                if (selected_owner) {
                    auto& group = time_groups[group_count - 1];
                    group.frames[0].read(input, origin);
                    group.frame_count = 1;
                }
            } else if (selected_owner) {
                auto& group = time_groups[group_count - 1];
                group.frames[group.frame_count++].read(input, origin);
            }
        }
        const auto groups = std::span(time_groups).first(group_count);
        std::optional<Impl::StreamConfig> au_format;
        for (const auto& group : groups) {
            const auto inputs = group.inputs();
            const auto config = impl_->inspect_config(inputs, origin);
            if (au_format && *au_format != config)
                fail(Status::invalid_access_unit, Stage::input, origin + inputs.front().byte_offset,
                     static_cast<int>(Eac3Error::inconsistent_substream_configuration));
            au_format = config;
        }
        if (impl_->format && impl_->format != au_format)
            fail(Status::configuration_changed, Stage::input, origin);

        if (!impl_->format) impl_->open(groups.front().inputs(), origin);
        Eac3DecodeResult result{};
        auto start = impl_->next_sample;
        for (const auto& group : groups) {
            const auto inputs = group.inputs();
            auto decoded = impl_->decode_group(inputs, au_id, origin, start);
            decoded.time_group_byte_offset = origin + group.byte_offset;
            start += decoded.scene->data().info.sample_count;
            result.frames.push_back(std::move(decoded));
        }
        impl_->format = au_format;
        impl_->next_sample = start;
        result.accepted_bytes = au.size();
        return result;
    } catch (const Eac3DecodeDiagnostic& diagnostic) {
        impl_->close();
        impl_->failed = true;
        return {diagnostic, 0, {}};
    } catch (const std::bad_alloc&) {
        impl_->close();
        impl_->failed = true;
        return {{Status::out_of_memory, Stage::input, -ENOMEM, origin, {}}, 0, {}};
    }
}

} // namespace ooa

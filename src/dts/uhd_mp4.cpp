// SPDX-License-Identifier: Apache-2.0
#include "uhd_mp4.hpp"
#include "uhd_fields.hpp"
#include "../container/mp4_index.hpp"

namespace ooa::dts {
namespace {
using namespace mp4;

// ETSI TS 103 491 Annex B. A fragment may interleave tracks across
// multiple runs. Only its first sample in each mdat must start a sync frame.
struct UhdFormat {
    using File = Mp4File;
    using Track = Mp4Track;
    using Sample = Mp4Sample;
    using Edit = Mp4Edit;
    struct Limits {
        static constexpr std::uint64_t max_box_bytes = 64u << 20;
        static constexpr std::uint64_t max_samples = 1u << 24;
    };
    using Extent = MediaExtent;
    UhdTrackType type;
    const ReadAt& read;
    std::vector<Extent> media{};
    static constexpr auto composition_error = "composition offsets in a DTS-UHD track";

    static bool selected(const File& file) { return file.uhd_entry_seen; }
    static bool select(File& file, Mp4Summary& summary, const std::vector<Box>& entries) {
        summary.uhd = std::ranges::any_of(entries, [](const Box& b) {
            return b.type == code("dtsy") || b.type == code("dtsx");
        });
        file.uhd_entry_seen |= summary.uhd;
        return summary.uhd;
    }

    void configure(Track& track, Mp4Summary& summary, const std::vector<Box>& info,
                   const std::vector<Box>& entries) const {
        const auto& entry = entries.front();
        if (!summary.track_id || summary.handler != "soun" || !find(info, code("smhd")))
            invalid(entry.offset, "invalid DTS-UHD sound track");
        if (entries.size() != 1) fail(Issue::unsupported, entry.offset, "multiple DTS-UHD sample descriptions");
        const auto parsed = parse_uhd_config(fourcc(entry.type), entry.body);
        if (!parsed)
            fail(parsed.error.starts_with("unsupported_") ? Issue::unsupported : Issue::invalid_data,
                 entry.body_offset + parsed.offset, std::string(parsed.error));
        const auto& config = parsed.config;
        summary.profile = config.profile;
        summary.sample_rate = config.sample_rate;
        summary.waveforms = config.waveforms;
        summary.presentations = config.presentations;
        summary.representation = config.representation;
        summary.channel_mask = config.channel_mask;
        local_media(info, config.data_reference_index, entry.offset, "DTS-UHD");
        if (track.timescale % config.clock_rate)
            invalid(entry.offset, "DTS-UHD timescale must be a multiple of the base clock");
        if (config.profile == 2) {
            // F.2.3 fixes a single main stream at 48 kHz with 1,024 ticks.
            // parse_uhd_config checks that tuple. Accept a channel mask
            // with exactly one presentation under the Annex B count rule.
            if (type == UhdTrackType::objects)
                fail(Issue::unsupported, entry.offset, "expected a DTS-UHD Profile 3 general mix");
            if (config.presentations != 1 || config.representation != 0)
                fail(Issue::unsupported, entry.offset, "expected one DTS-UHD Profile 2 channel presentation");
            track.full_channel = true;
        } else {
            // Table B-7 also defines 8x. Two XLL bands deliver at most
            // four PCM samples per base-clock tick.
            if (config.sample_rate > 4 * config.clock_rate)
                fail(Issue::unsupported, entry.offset, "DTS-UHD XLL sampling multiplier exceeds 4");
            if (config.stream_index || !matches_uhd_representation(config, 0))
                fail(Issue::unsupported, entry.offset, "expected a DTS-UHD Profile 3 main stream with channels, Ambisonics or objects");
            if (type == UhdTrackType::ace && config.representation != 0)
                fail(Issue::unsupported, entry.offset, "expected a DTS-UHD full-channel ACE track");
        }
        track.entries.push_back(config);
    }

    // F.3 and Table B-8 allow the same dtsy type 0 entry for an XLL bed
    // and a full mix. Each decoder still checks its chunk IDs.
    void select_mix(Track& track) const {
        if (track.samples.empty()) fail(Issue::unsupported, 0, "DTS-UHD track has no samples");
        const auto& config = track.entries.front();
        if (config.profile != 3 || config.representation != 0) return;
        const auto& first = track.samples.front();
        std::array<std::uint8_t, max_uhd_ftoc_bytes> buffer;
        auto prefix = std::span(buffer).first(std::min<std::size_t>(first.size, buffer.size()));
        if (!read(first.offset, prefix)) fail(Issue::read_error, first.offset, "cannot read DTS-UHD FTOC");
        BitReader bits(prefix);
        const auto ftoc = read_ftoc(prefix, bits, {}, false);
        if (ftoc.required) invalid(first.offset, "truncated_dts_uhd_frame");
        if (!ftoc.error.empty()) invalid(first.offset, std::string(ftoc.error));
        track.full_channel = ftoc.mix == UhdMix::full_channel;
        if (!track.full_channel) {
            if (type == UhdTrackType::ace)
                fail(Issue::unsupported, first.offset, "expected a DTS-UHD full-channel ACE track");
            return;
        }
        if (type == UhdTrackType::objects)
            fail(Issue::unsupported, first.offset, "expected a DTS-UHD Profile 3 general mix");
        // §6.4.6.1 fixes one presentation. A single type 0x01 ACE frame
        // has 1,024 samples at the unscaled base clock.
        if (config.presentations != 1 || std::popcount(config.channel_mask) != static_cast<int>(config.waveforms))
            invalid(first.offset, "DTS-UHD full mix disagrees with udts");
        if (config.frame_ticks != 1024 || config.sample_rate != config.clock_rate ||
            !valid_ace_channel_mask(config.channel_mask))
            fail(Issue::unsupported, first.offset, "unsupported DTS-UHD ACE timing or layout");
    }

    static void initial(Track& track, const std::vector<Box>& table, std::uint64_t) {
        apply_sync_samples(track, table);
        if (!track.samples.empty() && !track.samples.front().sync)
            invalid(track.samples.front().offset, "DTS-UHD track must start with a sync sample");
    }

    void validate(const Track& track, const Sample& sample) const {
        const auto& config = track.entries.front();
        const auto duration = config.frame_ticks * (track.timescale / config.clock_rate);
        if (sample.duration != duration) invalid(sample.offset, "DTS-UHD sample duration disagrees with udts");
        if (!track.samples.empty() && sample.decode_time != track.samples.back().decode_time + duration)
            fail(Issue::unsupported, sample.offset, "DTS-UHD requires a continuous timeline");
        if (sample.size < 4 || sample.size > config.max_payload)
            invalid(sample.offset, "DTS-UHD sample outside its payload budget");
        if (!track.fragmented) media_extent(media, sample, "DTS-UHD");
    }

    void fragment(const Track& track, const std::vector<Box>&, std::size_t first,
                  std::uint64_t) const {
        std::set<const Extent*> seen;
        for (std::size_t i = first; i < track.samples.size(); ++i) {
            const auto& sample = track.samples[i];
            if (seen.insert(media_extent(media, sample, "DTS-UHD")).second && !sample.sync)
                invalid(sample.offset, "DTS-UHD fragment must start each mdat with a sync sample");
        }
    }

    void finish(File& file) const {
        if (selected(file) && !file.movie_timescale) invalid(0, "empty movie timescale");
        // Fragmented tracks can have empty initial sample tables. Probe
        // only after all sample extents have been checked against mdat.
        if (type == UhdTrackType::transport) return;
        for (auto& track : file.tracks) {
            try {
                select_mix(track);
            } catch (const Failure& failure) {
                failure.report(file.all_tracks[track.index]);
            }
        }
        std::erase_if(file.tracks, [&](const Track& track) {
            return file.all_tracks[track.index].status != Mp4Result::Status::ok;
        });
    }
};
} // namespace

Mp4File read_uhd_mp4(std::uint64_t size, const mp4::ReadAt& read, UhdTrackType type) {
    return mp4::read_index(size, read, {}, UhdFormat{type, read});
}
} // namespace ooa::dts

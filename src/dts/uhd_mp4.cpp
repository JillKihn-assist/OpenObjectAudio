// SPDX-License-Identifier: Apache-2.0
#include "uhd_mp4.hpp"
#include "../container/mp4_index.hpp"

namespace ooa::dts {
namespace {
using namespace mp4;

void local_media(const std::vector<Box>& info, unsigned index, std::uint64_t where) {
    const auto* dinf = find(info, code("dinf"));
    if (!dinf) invalid(where, "missing DTS-UHD data information");
    const auto data = children(dinf->body, dinf->body_offset);
    const auto* dref = find(data, code("dref"));
    if (!dref) invalid(dinf->offset, "missing DTS-UHD data reference");
    auto c = dref->cursor();
    full_box(c);
    const auto count = c.u32();
    const auto refs = rest(c);
    if (refs.size() != count || !index || index > count) invalid(dref->offset, "invalid DTS-UHD data reference");
    const auto& ref = refs[index - 1];
    auto body = ref.cursor();
    if (ref.type != code("url ") || full_box(body).flags != 1 || body.remaining())
        fail(Issue::unsupported, ref.offset, "external DTS-UHD media");
}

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
    struct Extent { std::uint64_t begin, end; };
    UhdTrackType type;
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
        local_media(info, config.data_reference_index, entry.offset);
        if (track.timescale % config.clock_rate)
            invalid(entry.offset, "DTS-UHD timescale must be a multiple of the base clock");
        if (type == UhdTrackType::ace || (type == UhdTrackType::transport && config.profile == 2)) {
            // F.2.3 fixes a single main stream at 48 kHz with 1,024 ticks.
            // parse_uhd_config checks that tuple. Accept a channel mask
            // with exactly one presentation under the Annex B count rule.
            if (config.profile != 2 || config.presentations != 1 || config.representation != 0)
                fail(Issue::unsupported, entry.offset, "expected one DTS-UHD Profile 2 channel presentation");
        } else {
            // Table B-7 also defines 8x. Two XLL bands deliver at most
            // four PCM samples per base-clock tick.
            if (config.sample_rate > 4 * config.clock_rate)
                fail(Issue::unsupported, entry.offset, "DTS-UHD XLL sampling multiplier exceeds 4");
            if (config.profile != 3 || config.stream_index || !matches_uhd_representation(config, 0))
                fail(Issue::unsupported, entry.offset, "expected a DTS-UHD Profile 3 main stream with channels, Ambisonics or objects");
        }
        track.entries.push_back(config);
    }

    static void initial(Track& track, const std::vector<Box>& table, std::uint64_t) {
        if (const auto* stss = find(table, code("stss"))) {
            auto c = stss->cursor();
            full_box(c);
            const auto count = c.u32();
            if (c.remaining() != 4ULL * count) invalid(stss->offset, "invalid stss size");
            for (auto& sample : track.samples) sample.sync = false;
            std::uint32_t last{};
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto n = c.u32();
                if (n <= last || n > track.samples.size()) invalid(stss->offset, "invalid stss sample number");
                track.samples[n - 1].sync = true;
                last = n;
            }
        }
        if (!track.samples.empty() && !track.samples.front().sync)
            invalid(track.samples.front().offset, "DTS-UHD track must start with a sync sample");
    }

    // Each sample must fit one complete mdat payload, even if its file
    // offset is otherwise valid (e.g. it points into a box header).
    const Extent* extent(const Sample& sample) const {
        const auto it = std::ranges::upper_bound(media, sample.offset, {}, &Extent::begin);
        if (it == media.begin() || sample.offset + sample.size > (it - 1)->end)
            invalid(sample.offset, "DTS-UHD sample outside mdat");
        return &*(it - 1);
    }

    void validate(const Track& track, const Sample& sample) const {
        const auto& config = track.entries.front();
        const auto duration = config.frame_ticks * (track.timescale / config.clock_rate);
        if (sample.duration != duration) invalid(sample.offset, "DTS-UHD sample duration disagrees with udts");
        if (sample.decode_time != duration * std::uint64_t(track.samples.size()))
            fail(Issue::unsupported, sample.offset, "DTS-UHD requires a continuous timeline from zero");
        if (sample.size < 4 || sample.size > config.max_payload)
            invalid(sample.offset, "DTS-UHD sample outside its payload budget");
        if (!track.fragmented) extent(sample);
    }

    void fragment(const Track& track, const std::vector<Box>&, std::size_t first,
                  std::uint64_t) const {
        std::set<const Extent*> seen;
        for (std::size_t i = first; i < track.samples.size(); ++i) {
            const auto& sample = track.samples[i];
            if (seen.insert(extent(sample)).second && !sample.sync)
                invalid(sample.offset, "DTS-UHD fragment must start each mdat with a sync sample");
        }
    }

    static void finish(File& file) {
        if (selected(file) && !file.movie_timescale) invalid(0, "empty movie timescale");
    }
};
} // namespace

Mp4File read_uhd_mp4(std::uint64_t size, const mp4::ReadAt& read, UhdTrackType type) {
    return mp4::read_index(size, read, {}, UhdFormat{type});
}
} // namespace ooa::dts

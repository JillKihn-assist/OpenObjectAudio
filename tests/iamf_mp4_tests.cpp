// SPDX-License-Identifier: Apache-2.0
// IAMF tracks in ISO base media files: the 'iacb' descriptors and samples of
// plain and fragmented files, also beside a video track with composition
// offsets, decoding equal to the raw IA sequence, decoding from a later sample,
// 'roll' groups of equivalent files, every track's summary, and refusals of
// malformed or unsupported files.
#include "fixtures/iamf_mp4.hpp"
#include "ooa/iamf_mp4.hpp"
#include "ooa/iamf_reader.hpp"

#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace ooa;
using iamf_fixture::Bytes;
namespace mp4 = iamf_mp4_fixture;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr);                        \
    } while (false)

namespace {

IamfMp4File parse(const Bytes& file, IamfMp4Limits limits = {}) {
    return read_iamf_mp4(file.size(), [&](std::uint64_t offset, std::span<std::uint8_t> out) {
        if (offset > file.size() || out.size() > file.size() - offset) return false;
        std::memcpy(out.data(), file.data() + offset, out.size());
        return true;
    }, limits);
}

std::vector<IamfFrame> decode(const Bytes& sequence, IamfReaderConfig config) {
    IamfReader reader(config);
    std::vector<IamfFrame> out;
    const auto pushed = reader.push(sequence);
    CHECK(pushed == IamfStatus::ok || pushed == IamfStatus::need_input);
    const auto finished = reader.finish();
    CHECK(finished == IamfStatus::ok || finished == IamfStatus::end_of_stream);
    while (auto f = reader.pop()) out.push_back(std::move(*f));
    return out;
}

// The IA sequence of samples [first, end) of a track: descriptors, then the samples' bytes.
Bytes sequence(const Bytes& file, const IamfMp4Track& track, std::size_t first, std::size_t end) {
    Bytes out = track.descriptors;
    for (std::size_t i = first; i < end; ++i) {
        const auto& s = track.samples[i];
        out.insert(out.end(), file.begin() + static_cast<std::ptrdiff_t>(s.offset),
                   file.begin() + static_cast<std::ptrdiff_t>(s.offset + s.size));
    }
    return out;
}

void same_frame(const IamfFrame& a, const IamfFrame& b) {
    CHECK(a.info.start_sample == b.info.start_sample && a.info.sample_count == b.info.sample_count);
    CHECK(a.info.codec_valid.begin == b.info.codec_valid.begin && a.info.codec_valid.end == b.info.codec_valid.end);
    CHECK(a.elements.size() == b.elements.size());
    for (std::size_t e = 0; e < a.elements.size(); ++e) {
        const auto &x = a.elements[e], &y = b.elements[e];
        CHECK(x.element_id == y.element_id && x.planes.size() == y.planes.size());
        for (std::size_t p = 0; p < x.planes.size(); ++p)
            CHECK(x.planes[p].id == y.planes[p].id && x.planes[p].samples == y.planes[p].samples);
        CHECK(x.position.has_value() == y.position.has_value());
        if (x.position) {
            CHECK(x.position->subblocks.size() == y.position->subblocks.size());
            for (std::size_t s = 0; s < x.position->subblocks.size(); ++s) {
                const auto &p = x.position->subblocks[s], &q = y.position->subblocks[s];
                CHECK(p.begin_sample == q.begin_sample && p.end_sample == q.end_sample);
                CHECK(p.values[0][0].start == q.values[0][0].start);
            }
        }
    }
}

// A video track before or after the IAMF track, its samples with positive
// composition offsets (version 0 boxes) or negative ones (version 1), as
// B-frames have: in 'ctts' or in each 'trun', with default-base-is-moof or the
// legacy base, where the IAMF track's data follows the video track's.
constexpr mp4::Video video_before{true, 6000}, video_after{false, -3000};

void plain_and_fragmented_files() {
    const auto s = mp4::presentations();
    const auto raw = s.raw();
    for (const auto presentation : {1u, 2u}) {
        const auto reference = decode(raw, {.mix_presentation_id = presentation});
        CHECK(reference.size() == 4);
        const mp4::Options layouts[] = {
            {},
            {.co64 = true},
            {.samples_per_chunk = 2},
            {.leading_track = true, .large_mdat = true},
            {.fragmented = true},
            {.fragmented = true, .fragments = 2},
            {.fragmented = true, .fragments = 2, .base_is_moof = false, .leading_track = true},
            {.video = video_before},
            {.video = video_after},
            {.fragmented = true, .fragments = 2, .video = video_before},
            {.fragmented = true, .fragments = 2, .video = video_after},
            {.fragmented = true, .fragments = 2, .base_is_moof = false, .video = video_before},
            {.fragmented = true, .fragments = 2, .base_is_moof = false, .video = video_after},
        };
        for (const auto& options : layouts) {
            const auto file = mp4::write(s, options);
            const auto parsed = parse(file);
            CHECK(parsed.status == IamfMp4Status::ok && parsed.movie_timescale == 48000);
            const unsigned leading = options.leading_track, before = options.video && options.video->before;
            CHECK(parsed.track_count == 1 + leading + bool(options.video) && parsed.tracks.size() == 1);
            CHECK(parsed.all_tracks.size() == parsed.track_count);
            const auto& track = parsed.tracks.front();
            CHECK(track.index == leading + before);
            CHECK(track.track_id == track.index + 1 && track.timescale == 48000);
            if (options.video) {
                const auto& video = parsed.all_tracks[before ? leading : leading + 1];
                CHECK(!video.iamf && video.handler == "vide" && video.sample_entries == std::vector<std::string>{"avc1"});
            }
            // The IAMF track reads as the same track stored alone.
            auto alone_options = options;
            alone_options.video.reset();
            const auto alone = mp4::write(s, alone_options);
            const auto alone_track = parse(alone).tracks.front();
            CHECK(sequence(file, track, 0, 4) == sequence(alone, alone_track, 0, 4));
            for (std::size_t i = 0; i < 4; ++i)
                CHECK(track.samples[i].decode_time == alone_track.samples[i].decode_time &&
                      track.samples[i].duration == alone_track.samples[i].duration);
            CHECK(track.fragmented == options.fragmented && track.descriptors == s.descriptors);
            CHECK(Bytes(file.begin() + static_cast<std::ptrdiff_t>(track.descriptors_offset),
                        file.begin() + static_cast<std::ptrdiff_t>(track.descriptors_offset + s.descriptors.size())) ==
                  s.descriptors);
            CHECK(track.samples.size() == 4 && track.edits.empty() && !track.roll_distance && !track.roll_samples);
            std::uint64_t time = 0;
            for (std::size_t i = 0; i < 4; ++i) {
                const auto& sample = track.samples[i];
                CHECK(sample.decode_time == time && sample.duration == s.durations[i]);
                CHECK(sample.size == s.units[i].size());
                CHECK(Bytes(file.begin() + static_cast<std::ptrdiff_t>(sample.offset),
                            file.begin() + static_cast<std::ptrdiff_t>(sample.offset + sample.size)) == s.units[i]);
                time += sample.duration;
            }
            // Descriptors and samples decode exactly as the raw sequence with its temporal delimiters.
            const auto frames = decode(sequence(file, track, 0, 4), {.mix_presentation_id = presentation});
            CHECK(frames.size() == reference.size());
            for (std::size_t i = 0; i < frames.size(); ++i) {
                same_frame(frames[i], reference[i]);
                // Each sample lasts its frame's samples up to the end trim (section 6.2.2).
                CHECK(frames[i].info.codec_valid.end.value_or(frames[i].info.sample_count) ==
                      track.samples[i].duration);
                CHECK(frames[i].info.start_sample == static_cast<std::int64_t>(track.samples[i].decode_time));
            }
        }
    }
}

void decoding_from_a_later_sample() {
    const auto s = mp4::presentations();
    const auto reference = decode(s.raw(), {.mix_presentation_id = 1});
    for (const bool fragmented : {false, true}) {
        const auto file = mp4::write(s, {.fragmented = fragmented, .fragments = 2});
        const auto track = parse(file).tracks.front();
        CHECK(track.roll_distance.value_or(0) == 0);
        // LPCM has audio_roll_distance 0: the target sample itself starts decoding.
        for (std::size_t target = 0; target < 4; ++target) {
            const auto first = iamf_mp4_preroll_start(target, track.roll_distance.value_or(0));
            CHECK(first == target);
            const auto frames = decode(sequence(file, track, first, 4),
                                       {.mix_presentation_id = 1,
                                        .start_sample = static_cast<std::int64_t>(track.samples[first].decode_time)});
            CHECK(frames.size() == 4 - target);
            for (std::size_t i = 0; i < frames.size(); ++i) same_frame(frames[i], reference[target + i]);
        }
    }
    CHECK(iamf_mp4_preroll_start(5, -4) == 1 && iamf_mp4_preroll_start(2, -4) == 0);
    CHECK(iamf_mp4_preroll_start(3, 0) == 3 && iamf_mp4_preroll_start(3, 2) == 3);
}

void edits_and_roll_are_reported() {
    const auto s = mp4::presentations();
    for (const bool fragmented : {false, true}) {
        const auto parsed = parse(mp4::write(s, {.fragmented = fragmented, .edits = {{1840, 0}}, .roll = -2}));
        CHECK(parsed.status == IamfMp4Status::ok);
        const auto& track = parsed.tracks.front();
        CHECK(track.edits.size() == 1 && track.edits[0].segment_duration == 1840 && track.edits[0].media_time == 0);
        CHECK(track.roll_distance == -2);
    }
}

// The same 'roll' group written at movie level (an 'sbgp' in 'stbl' or, in
// fragmented files, in each 'traf'), as a version 2 default, or in each track
// fragment gives every sample the same distance, so the same pre-roll start.
// Descriptions that an 'sbgp' elsewhere leaves without the fragments' samples
// give none; a partial 'sbgp' counts only its samples. A description in
// 'stbl' or in each 'traf' that nothing maps, as libiamf's conformance files
// are written, stands for every sample of its scope, and roll_implied says so.
void roll_groups_of_equivalent_files() {
    using mp4::RollPlacement;
    const auto s = mp4::presentations();
    struct Case {
        mp4::Options options;
        std::optional<std::int16_t> distance;
        std::uint64_t members;
        bool implied;
    };
    const Case cases[] = {
        {{.roll = -2, .roll_placement = RollPlacement::movie}, -2, 4, false},
        {{.roll = -2, .roll_placement = RollPlacement::movie_default}, -2, 4, false},
        {{.video = video_before, .roll = -2}, -2, 4, false},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::movie}, -2, 4, false},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::movie_default}, -2, 4, false},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::fragment}, -2, 4, false},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::fragment_default}, -2, 4,
         false},
        {{.fragmented = true, .fragments = 2, .base_is_moof = false, .video = video_after, .roll = -2,
          .roll_placement = RollPlacement::fragment},
         -2, 4, false},
        {{.roll = -2, .roll_placement = RollPlacement::movie_described}, -2, 4, true},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::movie_described}, -2, 4,
         true},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::fragment_described}, -2,
         4, true},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::movie_unmapped}, {}, 0,
         false},
        {{.roll = -2, .roll_members = 1}, -2, 1, false},
        {{.fragmented = true, .fragments = 2, .roll = -2, .roll_placement = RollPlacement::fragment, .roll_members = 1},
         -2, 2, false},
    };
    for (const auto& [options, distance, members, implied] : cases) {
        const auto parsed = parse(mp4::write(s, options));
        CHECK(parsed.status == IamfMp4Status::ok);
        const auto& track = parsed.tracks.front();
        CHECK(track.roll_distance == distance && track.roll_samples == members && track.roll_implied == implied);
        CHECK(iamf_mp4_preroll_start(3, track.roll_distance.value_or(0)) == (distance ? 1u : 3u));
    }
}

// Every track is summarised in 'moov' order, and an IAMF track that cannot be
// read leaves the others readable; with none readable, the file reports the
// first one's reason.
void every_track_is_summarised() {
    const auto s = mp4::presentations();
    const auto file = mp4::write(s, {.leading_track = true, .video = video_before, .iacb_versions = {1, 2, 1}});
    const auto parsed = parse(file);
    CHECK(parsed.status == IamfMp4Status::ok && parsed.track_count == 5 && parsed.all_tracks.size() == 5);
    const auto& all = parsed.all_tracks;
    for (std::uint32_t i = 0; i < 5; ++i) CHECK(all[i].index == i && all[i].track_id == i + 1);
    CHECK(!all[0].iamf && all[0].handler == "soun" && all[0].sample_entries == std::vector<std::string>{"mp4a"});
    CHECK(!all[1].iamf && all[1].handler == "vide" && all[1].sample_entries == std::vector<std::string>{"avc1"});
    for (const auto i : {2u, 4u}) CHECK(all[i].iamf && all[i].status == IamfMp4Status::ok && all[i].message.empty());
    CHECK(all[3].iamf && all[3].status == IamfMp4Status::unsupported &&
          all[3].message.find("configurationVersion 2") != std::string::npos && all[3].error_offset > 0 &&
          std::string_view(reinterpret_cast<const char*>(file.data() + all[3].error_offset + 4), 4) == "iacb");
    CHECK(parsed.tracks.size() == 2 && parsed.tracks[0].index == 2 && parsed.tracks[1].index == 4);
    for (const auto& track : parsed.tracks) {
        CHECK(track.descriptors == s.descriptors && track.samples.size() == 4);
        for (std::size_t i = 0; i < 4; ++i)
            CHECK(Bytes(file.begin() + static_cast<std::ptrdiff_t>(track.samples[i].offset),
                        file.begin() + static_cast<std::ptrdiff_t>(track.samples[i].offset + track.samples[i].size)) ==
                  s.units[i]);
    }

    const auto unreadable = parse(mp4::write(s, {.video = video_after, .iacb_versions = {2}}));
    CHECK(unreadable.status == IamfMp4Status::unsupported && unreadable.tracks.empty());
    CHECK(unreadable.all_tracks.size() == 2 && unreadable.all_tracks[0].iamf && !unreadable.all_tracks[1].iamf);
    CHECK(unreadable.message == unreadable.all_tracks[0].message &&
          unreadable.error_offset == unreadable.all_tracks[0].error_offset);
}

// A per-track limit takes only the track that breaks it: of two LPCM tracks
// with 6 and 4 samples read with max_samples = 4, in a plain and a fragmented
// file, the 4-sample track stays readable, as without the limit, and the other
// one's summary gives the reason and where it was found.
void a_track_beyond_a_limit_leaves_the_others() {
    const auto s = mp4::presentations();
    auto longer = s;
    for (std::size_t i = 0; i < 2; ++i) {
        longer.units.push_back(s.units[i]);
        longer.durations.push_back(s.durations[i]);
    }
    for (const bool fragmented : {false, true}) {
        const auto file = mp4::write(s, {.fragmented = fragmented, .fragments = 2, .iacb_versions = {},
                                         .more_iamf = {longer, s}});
        const auto unlimited = parse(file);
        CHECK(unlimited.status == IamfMp4Status::ok && unlimited.tracks.size() == 2);
        CHECK(unlimited.tracks[0].samples.size() == 6 && unlimited.tracks[1].samples.size() == 4);
        const auto limited = parse(file, {.max_samples = 4});
        CHECK(limited.status == IamfMp4Status::ok && limited.tracks.size() == 1 && limited.all_tracks.size() == 2);
        const auto& kept = limited.tracks.front();
        CHECK(kept.index == 1 && kept.track_id == 2 && kept.samples.size() == 4 && kept.fragmented == fragmented);
        CHECK(sequence(file, kept, 0, 4) == sequence(file, unlimited.tracks[1], 0, 4));
        const auto& refused = limited.all_tracks[0];
        CHECK(refused.iamf && refused.status == IamfMp4Status::unsupported && refused.error_offset > 0 &&
              refused.message.find("too many samples") != std::string::npos);
        CHECK(limited.all_tracks[1].status == IamfMp4Status::ok);
    }
}

void refusals() {
    const auto s = mp4::presentations();
    auto expect = [](const IamfMp4File& f, IamfMp4Status status, std::string_view text) {
        if (f.status != status || f.message.find(text) == std::string::npos)
            throw std::runtime_error("expected '" + std::string(text) + "', got '" + f.message + "'");
        CHECK(f.tracks.empty());
    };
    expect(parse(s.raw()), IamfMp4Status::not_mp4, "ftyp");
    expect(parse(Bytes{0, 0, 0}), IamfMp4Status::not_mp4, "not an ISO");
    auto none = parse(mp4::write(s, {.leading_track = true, .iacb_versions = {}}));
    expect(none, IamfMp4Status::no_iamf_track, "no IAMF track");
    CHECK(!none.iamf_entry_seen && none.track_count == 1);

    const auto file = mp4::write(s);
    auto cut = Bytes(file.begin(), file.end() - 40);
    expect(parse(cut), IamfMp4Status::invalid_data, "past the end of the file");
    expect(parse(mp4::write(s, {.chunk_offset_shift = 1u << 20})), IamfMp4Status::invalid_data,
           "sample data past the end");
    expect(parse(mp4::write(s, {.extra_timed_samples = 2})), IamfMp4Status::invalid_data, "sample counts differ");
    // Composition offsets stay refused in an IAMF track, beside video or not.
    for (const auto& options : {mp4::Options{.composition_offsets = true},
                                mp4::Options{.video = video_before, .composition_offsets = true},
                                mp4::Options{.fragmented = true, .composition_offsets = true},
                                mp4::Options{.fragmented = true, .video = video_after, .composition_offsets = true}})
        expect(parse(mp4::write(s, options)), IamfMp4Status::invalid_data, "composition offsets in an IAMF track");
    auto version = parse(mp4::write(s, {.iacb_versions = {2}}));
    expect(version, IamfMp4Status::unsupported, "configurationVersion 2");
    CHECK(version.iamf_entry_seen);
    expect(parse(mp4::write(s, {.second_entry = true})), IamfMp4Status::unsupported, "several sample entries");
    expect(parse(file, {.max_samples = 3}), IamfMp4Status::unsupported, "too many samples");
    expect(parse(file, {.max_box_bytes = 64}), IamfMp4Status::unsupported, "larger than the limit");
    expect(parse(mp4::write(s, {.fragmented = true}), {.max_samples = 3}), IamfMp4Status::unsupported,
           "too many samples");
    const auto failing = read_iamf_mp4(file.size(), [](std::uint64_t, std::span<std::uint8_t>) { return false; });
    expect(failing, IamfMp4Status::read_error, "read failed");

    // Every truncation is refused without reading outside the file.
    for (std::size_t length = 8; length < file.size(); length += 7)
        CHECK(parse(Bytes(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(length))).status !=
              IamfMp4Status::ok);
}

} // namespace

int main() {
    try {
        plain_and_fragmented_files();
        decoding_from_a_later_sample();
        edits_and_roll_are_reported();
        roll_groups_of_equivalent_files();
        every_track_is_summarised();
        a_track_beyond_a_limit_leaves_the_others();
        refusals();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

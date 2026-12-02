// SPDX-License-Identifier: Apache-2.0
// IAMF tracks in ISO base media files: the 'iacb' descriptors and samples of
// plain and fragmented files, decoding equal to the raw IA sequence, decoding
// from a later sample, and refusals of malformed or unsupported files.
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
        };
        for (const auto& options : layouts) {
            const auto file = mp4::write(s, options);
            const auto parsed = parse(file);
            CHECK(parsed.status == IamfMp4Status::ok && parsed.movie_timescale == 48000);
            CHECK(parsed.track_count == (options.leading_track ? 2u : 1u) && parsed.tracks.size() == 1);
            const auto& track = parsed.tracks.front();
            CHECK(track.index == (options.leading_track ? 1u : 0u));
            CHECK(track.track_id == (options.leading_track ? 2u : 1u) && track.timescale == 48000);
            CHECK(track.fragmented == options.fragmented && track.descriptors == s.descriptors);
            CHECK(Bytes(file.begin() + static_cast<std::ptrdiff_t>(track.descriptors_offset),
                        file.begin() + static_cast<std::ptrdiff_t>(track.descriptors_offset + s.descriptors.size())) ==
                  s.descriptors);
            CHECK(track.samples.size() == 4 && track.edits.empty() && !track.roll_distance);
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

void refusals() {
    const auto s = mp4::presentations();
    auto expect = [](const IamfMp4File& f, IamfMp4Status status, std::string_view text) {
        if (f.status != status || f.message.find(text) == std::string::npos)
            throw std::runtime_error("expected '" + std::string(text) + "', got '" + f.message + "'");
        CHECK(f.tracks.empty());
    };
    expect(parse(s.raw()), IamfMp4Status::not_mp4, "ftyp");
    expect(parse(Bytes{0, 0, 0}), IamfMp4Status::not_mp4, "not an ISO");
    auto none = parse(mp4::write(s, {.leading_track = true, .iamf_track = false}));
    expect(none, IamfMp4Status::no_iamf_track, "no IAMF track");
    CHECK(!none.iamf_entry_seen && none.track_count == 1);

    const auto file = mp4::write(s);
    auto cut = Bytes(file.begin(), file.end() - 40);
    expect(parse(cut), IamfMp4Status::invalid_data, "past the end of the file");
    expect(parse(mp4::write(s, {.chunk_offset_shift = 1u << 20})), IamfMp4Status::invalid_data,
           "sample data past the end");
    expect(parse(mp4::write(s, {.extra_timed_samples = 2})), IamfMp4Status::invalid_data, "sample counts differ");
    expect(parse(mp4::write(s, {.composition_offsets = true})), IamfMp4Status::invalid_data, "composition offsets");
    auto version = parse(mp4::write(s, {.iacb_version = 2}));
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
        refusals();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

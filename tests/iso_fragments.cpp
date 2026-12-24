// SPDX-License-Identifier: Apache-2.0
#include "../src/container/audio_file.hpp"
#include "fixtures/iamf_mp4.hpp"

#include <cstring>
#include <iostream>

namespace {
using namespace ooa::container;
using namespace iamf_mp4_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

Bytes words(std::initializer_list<std::uint32_t> values) {
    Bytes bytes;
    for (auto value : values) be32(bytes, value);
    return bytes;
}

Bytes entry(bool mlpa) {
    Bytes body(6);
    be16(body, 1);
    append(body, Bytes(8));
    be16(body, 2);
    be16(body, 16);
    be32(body, 0);
    be32(body, mlpa ? 48000u : 48000u << 16);
    append(body, mlpa ? box("dmlp", Bytes(10)) : box("dec3", {0x0e, 0, 0x20, 0x0f, 0}));
    return box(mlpa ? "mlpa" : "ec-3", body);
}

Bytes initialization() {
    Bytes movie = full("mvhd", 0, 0, words({0, 0, 1000, 0}));
    append(movie, track_box(1, 90000, video_entry(), 1, empty_tables(), {}, "vide"));
    append(movie, track_box(2, 90000, entry(false), 1, empty_tables(), {}));
    append(movie, track_box(3, 10000, entry(true), 1, empty_tables(), {}));
    Bytes defaults = full("trex", 0, 0, words({1, 1, 900, 5, 0}));
    append(defaults, full("trex", 0, 0, words({2, 1, 2880, 12, 0x10000})));
    append(defaults, full("trex", 0, 0, words({3, 1, 0, 0, 0})));
    append(movie, box("mvex", defaults));
    Bytes file = box("ftyp", {'i', 's', 'o', '6', 0, 0, 0, 0});
    append(file, box("moov", movie));
    return file;
}

// Coded payloads are opaque to the indexer. Their first byte identifies
// the track and ordinal independently of any offsets signalled in trun.
Bytes segment(unsigned i, std::uint32_t position, bool encrypted = false) {
    auto header = [&](std::uint32_t delta) {
        Bytes moof = full("mfhd", 0, 0, words({i + 1}));
        Bytes video = full("tfhd", 0, 0x20000, words({1}));
        append(video, full("tfdt", 0, 0, words({i * 900})));
        append(video, full("trun", 0, 1, words({1, delta})));
        append(moof, box("traf", video));

        // No base or first run offset. Start after the ignored video.
        Bytes ec3 = full("tfhd", 0, 0, words({2}));
        append(ec3, full("tfdt", 0, 0, words({i * 5760})));
        append(ec3, full("trun", 0, 4, words({1, 0})));
        append(ec3, full("trun", 0, 1, words({1, 38})));
        if (encrypted) {
            append(ec3, full("saiz", 0, 0, {8, 0, 0, 0, 2}));
            append(ec3, full("senc", 0, 0, words({2, 0, 1, 0, 2})));
        }
        append(moof, box("traf", ec3));

        // Absolute base at the last AU, signed offset for the first run.
        Bytes mlpa = full("tfhd", 0, 0x39, words({3, 0, position + delta + 55, 8, 12, 0}));
        append(mlpa, full("tfdt", 1, 0, words({0, i * 25})));
        append(mlpa, full("trun", 1, 0x201, words({2, static_cast<std::uint32_t>(-38), 12, 14})));
        append(mlpa, full("trun", 0, 0x301, words({1, 0, 9, 13})));
        append(moof, box("traf", mlpa));
        return box("moof", moof);
    };
    Bytes out = header(static_cast<std::uint32_t>(header(0).size()) + 8);
    Bytes payload(5, 1);
    append(payload, Bytes(12, static_cast<std::uint8_t>(20 + i * 2)));
    append(payload, Bytes(12, static_cast<std::uint8_t>(30 + i * 3)));
    append(payload, Bytes(14, static_cast<std::uint8_t>(31 + i * 3)));
    append(payload, Bytes(12, static_cast<std::uint8_t>(21 + i * 2)));
    append(payload, Bytes(13, static_cast<std::uint8_t>(32 + i * 3)));
    append(out, box("mdat", payload));
    return out;
}

Bytes movie(bool navigation) {
    auto file = initialization();
    const auto length = static_cast<std::uint32_t>(segment(0, 0).size());
    if (navigation) {
        append(file, box("styp", {'m','s','d','h',0,0,0,0}));
        append(file, full("sidx", 1, 0, words({3, 10000, 0, 0, 0, 0, 2, length, 25, 0, length, 25, 0})));
    }
    const auto position = static_cast<std::uint32_t>(file.size());
    append(file, segment(0, position));
    append(file, segment(1, position + length));
    if (navigation) {
        Bytes index;
        for (const auto id : {2u, 3u}) {
            // 2-byte traf, 3-byte trun and 4-byte sample number.
            Bytes table = words({id, 0x1b, 2});
            for (auto i : {0u, 1u}) {
                be32(table, (id == 2 ? 5760u : 25u) * i);
                be32(table, position + i * length);
                be16(table, id);
                append(table, {0, 0, 1});
                be32(table, 1);
            }
            append(index, full("tfra", 0, 0, table));
        }
        append(index, full("mfro", 0, 0, words({static_cast<std::uint32_t>(index.size()) + 24})));
        append(file, box("mfra", index));
    }
    return file;
}

AudioFile read(const Bytes& movie) {
    return read_iso_audio(movie.size(), [&](std::uint64_t at, std::span<std::uint8_t> out) {
        CHECK(at <= movie.size() && out.size() <= movie.size() - at);
        std::memcpy(out.data(), movie.data() + at, out.size());
        return true;
    });
}

void packets() {
    for (bool navigation : {false, true}) {
        const auto bytes = movie(navigation);
        const auto file = read(bytes);
        if (file.status != Status::ok) throw std::runtime_error(file.message);
        CHECK(file.track_count == 3 && file.tracks.size() == 2);
        const auto& ec3 = file.tracks[0];
        const auto& mlpa = file.tracks[1];
        for (const auto& track : file.tracks)
            if (track.status != Status::ok) throw std::runtime_error(track.message);
        CHECK(ec3.index == 1 && ec3.codec == Codec::eac3 && ec3.fragmented && ec3.timescale == 90000);
        CHECK(mlpa.index == 2 && mlpa.codec == Codec::truehd && mlpa.fragmented && mlpa.timescale == 10000);
        CHECK(ec3.packets.size() == 4 && mlpa.packets.size() == 6);
        for (unsigned i = 0; i < 4; ++i) {
            const auto& p = ec3.packets[i];
            CHECK(p.pts == 2880 * i && p.duration == 2880 && p.sync == (i % 2 == 0));
            CHECK(p.size == 12);
            const auto part = std::span(bytes).subspan(p.offset, p.size);
            CHECK(std::ranges::all_of(part, [i](auto b) { return b == 20 + i; }));
        }
        constexpr unsigned sizes[] = {12, 14, 13};
        for (unsigned i = 0; i < 6; ++i) {
            const auto& p = mlpa.packets[i];
            CHECK(p.pts == 25 * i / 3 && p.duration == (i % 3 == 2 ? 9 : 8));
            CHECK(p.size == sizes[i % 3]);
            const auto part = std::span(bytes).subspan(p.offset, p.size);
            CHECK(std::ranges::all_of(part, [i](auto b) { return b == 30 + i; }));
        }
    }
}

// Replace a 32-bit field in the nth box body of this fixture.
AudioFile changed(std::string_view name, unsigned n, unsigned field, std::uint32_t value) {
    auto bytes = movie(true);
    auto first = bytes.begin();
    while (n--) {
        const auto match = std::ranges::search(first, bytes.end(), name.begin(), name.end());
        CHECK(!match.empty());
        first = match.end();
    }
    const auto replacement = words({value});
    std::copy(replacement.begin(), replacement.end(), first + field);
    return read(bytes);
}

void protected_track() {
    // A protected later fragment invalidates the complete E-AC-3 track.
    // The interleaved TrueHD samples still occupy their original ranges.
    auto protected_file = initialization();
    append(protected_file, segment(0, static_cast<std::uint32_t>(protected_file.size())));
    append(protected_file, segment(1, static_cast<std::uint32_t>(protected_file.size()), true));
    const auto file = read(protected_file);
    CHECK(file.status == Status::ok && file.tracks.size() == 2);
    const auto& ec3 = file.tracks[0];
    CHECK(ec3.status == Status::unsupported && ec3.encrypted && ec3.packets.empty());
    const auto& mlpa = file.tracks[1];
    CHECK(mlpa.status == Status::ok && !mlpa.encrypted && mlpa.packets.size() == 6);
    CHECK(protected_file[mlpa.packets.back().offset] == 35);
}

void damaged() {
    // Shared structures affect both tracks, including the unselected video.
    auto orphan = initialization();
    append(orphan, box("mdat", {1, 2}));
    append(orphan, segment(0, static_cast<std::uint32_t>(orphan.size())));
    CHECK(read(orphan).status == Status::invalid_data);
    CHECK(changed("trex", 1, 4, 7).status == Status::invalid_data);
    CHECK(changed("mfhd", 2, 4, 3).status == Status::invalid_data);
    CHECK(changed("tfhd", 1, 4, 7).status == Status::invalid_data);
    CHECK(changed("tfdt", 1, 0, 0x02000000).status == Status::invalid_data);
    CHECK(changed("trun", 1, 4, UINT32_MAX).status == Status::invalid_data);
    CHECK(changed("trun", 3, 8, 37).status == Status::invalid_data); // Inter-track overlap.
    CHECK(changed("trun", 4, 8, 0x80000000).status == Status::invalid_data); // Offset underflow.
    CHECK(changed("trun", 5, 16, 12).status == Status::invalid_data); // Unclaimed byte.
    CHECK(changed("tfra", 1, 20, 0).status == Status::invalid_data);
    CHECK(changed("mfro", 1, 4, 0).status == Status::invalid_data);

    // Timing errors on just the TrueHD track leave the E-AC-3 packets intact.
    for (const auto& file : {changed("tfdt", 6, 8, 26), changed("trun", 5, 12, 8),
                             changed("sidx", 1, 8, 48000), changed("sidx", 1, 36, 3),
                             changed("tfra", 2, 16, 1)}) {
        CHECK(file.status == Status::ok && file.tracks.size() == 2);
        CHECK(file.tracks[0].status == Status::ok && file.tracks[0].packets.size() == 4);
        CHECK(file.tracks[1].status == Status::invalid_data && file.tracks[1].packets.empty());
    }
}
} // namespace

int main() {
    try {
        packets();
        protected_track();
        damaged();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

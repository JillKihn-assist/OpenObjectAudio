// SPDX-License-Identifier: Apache-2.0
#include "../src/container/iso_audio.hpp"
#include "fixtures/iamf_mp4.hpp"

#include <bit>
#include <cstring>
#include <span>

namespace {
using namespace ooa::container;
using namespace iamf_mp4_fixture;

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr); } while (false)

Bytes words(std::initializer_list<std::uint32_t> values) {
    Bytes bytes;
    for (auto value : values) be32(bytes, value);
    return bytes;
}

Bytes sound(std::string_view type, Bytes config, unsigned version = 0, unsigned rate = 48000) {
    Bytes bytes(6);
    be16(bytes, 1);
    be16(bytes, version);
    append(bytes, Bytes(6));
    be16(bytes, version == 2 ? 3 : 2);
    be16(bytes, 16);
    be32(bytes, version ? 0xfffe0000 : 0);
    be32(bytes, version == 2 ? 65536 : type == "mlpa" ? rate : rate << 16);
    if (version == 1) append(bytes, words({1536, 0, 0, 2}));
    if (version == 2) {
        be32(bytes, 72);
        be64(bytes, std::bit_cast<std::uint64_t>(double(rate)));
        append(bytes, words({6, 0x7f000000, 0, 0, 0, 1536}));
    }
    if (version) {
        Bytes wave = box("frma", Bytes(type.begin(), type.end()));
        append(wave, config);
        config = box("wave", wave);
    }
    append(bytes, config);
    return box(type, bytes);
}

Bytes tables(unsigned at, unsigned ticks, unsigned size = 16, unsigned count = 1) {
    auto bytes = full("stts", 0, 0, words({1, count, ticks}));
    append(bytes, full("stsc", 0, 0, words({1, 1, count, 1})));
    append(bytes, full("stsz", 0, 0, words({size, count})));
    append(bytes, full("stco", 0, 0, words({1, at})));
    return bytes;
}

Bytes edit_list() {
    auto rows = words({3});
    for (const auto start : {-1, 631, 3}) {
        be64(rows, 2);
        be64(rows, static_cast<std::uint64_t>(start));
        be32(rows, 65536);
    }
    return box("edts", full("elst", 1, 0, rows));
}

const auto dec3 = box("dec3", {0x0e, 0, 0x20, 0x0f, 0});
const auto ec3 = sound("ec-3", dec3);
const auto mlpa = sound("mlpa", box("dmlp", Bytes(10)));

AudioFile parse(const Bytes& input, std::uint64_t begin, std::uint64_t end) {
    const ReadAt read = [&](std::uint64_t at, std::span<std::uint8_t> bytes) {
        CHECK(at <= input.size() && bytes.size() <= input.size() - at);
        // Indexing never loads an mdat payload, even one before moov.
        CHECK(at + bytes.size() <= begin || at >= end);
        std::memcpy(bytes.data(), input.data() + at, bytes.size());
        return true;
    };
    CHECK(recognizes_iso_audio(input.size(), read));
    return read_iso_audio(input.size(), read);
}

void interleaved() {
    Bytes bytes = box("ftyp", {'i', 's', 'o', '6', 0, 0, 0, 0});
    // E-AC-3 occupies two chunks around the TrueHD sample. Use 4-bit
    // packed sizes with an odd count, plus 64-bit absolute chunk offsets.
    Bytes media(10, 0x1a);
    append(media, Bytes(12, 0x1b));
    append(media, Bytes(16, 0x2a));
    append(media, Bytes(14, 0x1c));
    append(bytes, box("mdat", media));
    auto stbl = full("stts", 0, 0, words({1, 3, 2880}));
    append(stbl, full("stsc", 0, 0, words({2, 1, 2, 1, 2, 1, 1})));
    auto sizes = words({4, 3});
    append(sizes, {0xac, 0xe0});
    append(stbl, full("stz2", 0, 0, sizes));
    append(stbl, full("co64", 0, 0, words({2, 0, 24, 0, 62})));
    append(stbl, full("stss", 0, 0, words({2, 1, 3})));
    auto movie = full("mvhd", 0, 0, words({0, 0, 90000, 8640}));
    append(movie, track_box(7, 90000, video_entry(), 1, empty_tables(),
                            box("udta", box("name", {'F', 'i', 'l', 'm', 0})), "vide"));
    auto pcm = track_box(3, 48000, sound("sowt", {}), 1, empty_tables(), {});
    const auto tkhd = std::ranges::search(pcm, std::string_view("tkhd"));
    tkhd.end()[3] = 6; // in_movie and in_preview, disabled
    const auto mdhd = std::ranges::search(pcm, std::string_view("mdhd"));
    mdhd.end()[20] = mdhd.end()[21] = 0; // QuickTime English
    append(movie, pcm);
    append(movie, track_box(14, 90000, ec3, 1, stbl, edit_list()));
    append(movie, track_box(99, 48000, mlpa, 1, tables(46, 40), {}));
    append(bytes, box("moov", movie));
    const auto file = parse(bytes, 24, 76);
    CHECK(file.status == Status::ok && file.track_count == 4 && file.movie_timescale == 90000);
    CHECK(file.other_tracks.size() == 1);
    const auto& video = file.other_tracks.front();
    CHECK(video.index == 0 && video.track_id == 7 && video.media_type == "video" && video.is_default);
    CHECK(video.name == "Film" && video.language == "und" && video.timescale == 90000);
    CHECK(video.codec_name == "h264" && video.sample_entry == "avc1" && video.packets.empty());
    CHECK(file.tracks.size() == 3 && file.tracks[0].index == 1 && file.tracks[0].status == Status::unsupported);
    const auto& unsupported = file.tracks[0];
    CHECK(!unsupported.is_default && unsupported.language == "eng" && unsupported.codec == Codec::unknown);
    CHECK(unsupported.codec_name == "pcm_s16le" && unsupported.channels == 2 && unsupported.sample_rate == 48000);
    const auto& track = file.tracks[1];
    CHECK(track.index == 2 && track.track_id == 14 && track.codec == Codec::eac3 && track.status == Status::ok);
    CHECK(track.is_default && !track.encrypted);
    CHECK(track.declared_channels == 2 && track.channels == 6);
    CHECK(track.timescale == 90000 && track.sample_rate == 48000 && track.language == "und");
    CHECK(track.edits.size() == 3 && track.edits[0].media_time == -1 && track.edits[1].media_time == 631 &&
          track.edits[1].segment_duration == 2 && track.edits[2].media_time == 3);
    CHECK(track.packets.size() == 3);
    for (unsigned i = 0; i < 3; ++i) {
        const auto& packet = track.packets[i];
        CHECK(packet.pts == i * 2880 && packet.duration == 2880 && packet.sync == (i != 1));
        CHECK(packet.size == 10 + 2 * i);
        const auto part = std::span(bytes).subspan(packet.offset, packet.size);
        CHECK(std::ranges::all_of(part, [i](auto value) { return value == 0x1a + i; }));
    }
    const auto& other = file.tracks[2];
    CHECK(other.codec == Codec::truehd && other.status == Status::ok && other.index == 3 && other.track_id == 99);
    CHECK(other.packets.size() == 1 && other.packets[0].offset == 46 && other.packets[0].duration == 40);
    CHECK(other.edits.empty() && other.timescale == 48000 && other.decoder_config.size() == 10);
}

void wide_offsets() {
    // A sparse read callback models a large media atom without materialising it.
    constexpr auto payload = (std::uint64_t{1} << 32) + 32;
    constexpr auto movie_at = payload + 16;
    auto header = words({1});
    tag(header, "mdat");
    be64(header, movie_at);
    auto stbl = full("stts", 0, 0, words({1, 1, 3072}));
    append(stbl, full("stsc", 0, 0, words({1, 1, 1, 1})));
    append(stbl, full("stsz", 0, 0, words({16, 1})));
    append(stbl, full("co64", 0, 0, words({1, 1, 32})));
    auto edits = box("edts", full("elst", 0, 0, words({1, 1400, 86, 65536})));
    auto movie = full("mvhd", 0, 0, words({0, 0, 48000, 1400}));
    append(movie, track_box(42, 96000, ec3, 1, stbl, edits));
    auto field = [](std::string_view type, std::string_view value) {
        return full(type, 0, 0, Bytes(value.begin(), value.end()));
    };
    auto tag_body = field("mean", "com.apple.iTunes");
    append(tag_body, field("name", "iTunSMPB"));
    Bytes metadata(4);
    tag(metadata, " 00000000 00000060 00000000 00000000000017A0");
    append(tag_body, full("data", 0, 0, metadata));
    append(movie, box("udta", full("meta", 0, 0, box("ilst", box("----", tag_body)))));
    auto moov = box("moov", movie);
    const auto parse_file = [&] {
        return read_iso_audio(movie_at + moov.size(), [&](std::uint64_t at, std::span<std::uint8_t> bytes) {
            const auto& data = at < movie_at ? header : moov;
            if (at >= movie_at) at -= movie_at;
            CHECK(at <= data.size() && bytes.size() <= data.size() - at);
            std::memcpy(bytes.data(), data.data() + at, bytes.size());
            return true;
        });
    };
    auto file = parse_file();
    CHECK(file.status == Status::ok && file.tracks.size() == 1);
    const auto& track = file.tracks[0];
    CHECK(track.status == Status::ok && track.initial_padding == 48 && track.edits[0].media_time == 86);
    CHECK(track.packets.size() == 1 && track.packets[0].offset == payload && track.packets[0].pts == 0);
    // Clear the self-contained reference while keeping the same packet offsets.
    const auto url = std::ranges::search(moov, std::string_view("url "));
    CHECK(!url.empty());
    url.end()[3] = 0;
    const auto external = parse_file();
    CHECK(external.tracks[0].status == Status::unsupported && external.tracks[0].packets.empty());
}

// Self-contained QuickTime with a leading wide atom and no ftyp.
AudioTrack one(Bytes entry, const Bytes& table, const Bytes& edits = {}, unsigned clock = 48000) {
    Bytes bytes = box("wide", {});
    append(bytes, box("mdat", Bytes(48, 0x75)));
    auto movie = full("mvhd", 1, 0, words({0, 0, 0, 0, 48000, 0, 0}));
    append(movie, track_box(1, clock, entry, 1, table, edits));
    append(bytes, box("moov", movie));
    auto file = parse(bytes, 16, 64);
    CHECK(file.status == Status::ok && file.tracks.size() == 1);
    return std::move(file.tracks.front());
}

void descriptions() {
    for (unsigned version : {0u, 1u, 2u}) {
        const Bytes config{0x10, 0x3d, 0xe0};
        const auto track = one(sound("ac-3", box("dac3", config), version), tables(16, 1536));
        CHECK(track.status == Status::ok && track.codec == Codec::ac3 && track.decoder_config == config);
        CHECK(track.sample_rate == 48000 && track.declared_channels == (version == 2 ? 6 : 2));
        CHECK(track.channels == 6);
    }
    const auto two = box("dec3", {0x0e, 1, 0x20, 0x02, 0, 0x20, 0x0f, 0});
    const auto primary = one(sound("ec-3", two), tables(16, 1536));
    CHECK(primary.status == Status::ok && primary.channels == 1 && primary.declared_channels == 2);
    Bytes description(10);
    description[0] = 0x10;
    const auto high = one(sound("mlpa", box("dmlp", description), 0, 96000), tables(16, 40));
    CHECK(high.status == Status::ok && high.sample_rate == 96000 && high.packets.size() == 1);
    CHECK(one(sound("mlpa", box("dmlp", description)), tables(16, 40)).status == Status::invalid_data);
    for (const auto type : {"dtsc", "dtsh", "dtsl", "dtse"}) {
        const std::string_view tag(type);
        auto ddts = words({96000, 0, 0});
        const auto construction = tag == "dtsc" ? 1 : tag == "dtsh" ? 14 : tag == "dtsl" ? 17 : 18;
        append(ddts, {24, static_cast<std::uint8_t>(0x40 | (construction << 1)), 0, 0, 0, 0, 0, 0});
        const auto track = one(sound(type, box("ddts", ddts)), tables(16, 512));
        CHECK(track.status == Status::ok && track.codec == Codec::dts && track.sample_rate == 96000);
        CHECK(track.sample_entry == type && track.decoder_config == ddts && track.packets[0].duration == 512);
    }
    CHECK(one(sound("dtse", {}), tables(16, 4096)).status == Status::ok);
}

void directory_metadata() {
    const auto table = tables(16, 1536);
    const auto title = box("udta", box("name", {0xe6, 0x97, 0xa5, 0xe8, 0xaa, 0x9e}));
    auto track = track_box(5, 48000, ec3, 1, table, title);
    const auto mdhd = std::ranges::search(track, std::string_view("mdhd"));
    mdhd.end()[20] = 0;
    mdhd.end()[21] = 11; // QuickTime Japanese
    const auto read = [&] {
        auto movie = full("mvhd", 0, 0, words({0, 0, 48000, 1536}));
        append(movie, track);
        auto file = box("wide", {});
        append(file, box("mdat", Bytes(16)));
        append(file, box("moov", movie));
        return parse(file, 16, 32).tracks.at(0);
    };
    const auto legacy = read();
    CHECK(legacy.name == "\xe6\x97\xa5\xe8\xaa\x9e" && legacy.language == "jpn");

    // Append elng as a sibling of mdhd in the final mdia box.
    append(track, full("elng", 0, 0, {'j', 'a', '-', 'J', 'P', 0}));
    const auto mdia = std::ranges::search(track, std::string_view("mdia")).begin() - 4;
    for (auto first : {track.begin(), mdia}) {
        const auto size = words({static_cast<std::uint32_t>(track.end() - first)});
        std::copy(size.begin(), size.end(), first);
    }
    CHECK(read().language == "ja-JP");
    std::ranges::search(track, std::string_view("name")).end()[0] = 0xff;
    std::ranges::search(track, std::string_view("elng")).end()[4] = 0xff;
    const auto invalid = read();
    CHECK(invalid.language == "jpn" && invalid.name.empty() && invalid.packets.size() == 1);

    const auto integer = one(sound("ipcm", full("pcmC", 0, 0, {1, 24})), table);
    const auto floating = one(sound("fpcm", full("pcmC", 0, 0, {0, 32})), table);
    CHECK(integer.codec_name == "pcm_s24le" && integer.bit_depth == 24 && integer.status == Status::unsupported);
    CHECK(floating.codec_name == "pcm_f32be" && floating.bit_depth == 32 && floating.status == Status::unsupported);
    const auto quicktime = one(sound("in24", box("enda", {0, 1}), 1), table);
    CHECK(quicktime.codec_name == "pcm_s24le" && quicktime.status == Status::unsupported);
}

void descriptors() {
    // ES, DecoderConfig and SL descriptors in the four-byte size form.
    Bytes descriptors{3, 0x80, 0x80, 0x80, 27, 0, 1, 0, 4, 0x80, 0x80, 0x80, 13, 0xa9, 0x15};
    append(descriptors, Bytes(11));
    append(descriptors, {6, 0x80, 0x80, 0x80, 1, 2});
    const auto read = [&] { return one(sound("mp4a", full("esds", 0, 0, descriptors)), tables(16, 512)); };
    const auto core = read();
    CHECK(core.status == Status::ok && core.codec == Codec::dts && core.packets.size() == 1);
    auto dts = descriptors;
    descriptors[13] = 0x40; // MPEG-4 Audio without a DecoderSpecificInfo.
    const auto unknown = read();
    CHECK(unknown.status == Status::unsupported && unknown.codec_name.empty());
    descriptors[4] += 4;
    descriptors[12] += 4;
    descriptors.insert(descriptors.begin() + 26, {5, 2, 0x11, 0x90}); // AAC LC at 48 kHz, stereo
    const auto aac = read();
    CHECK(aac.status == Status::unsupported && aac.codec_name == "aac" && aac.packets.empty());
    descriptors = std::move(dts);
    descriptors[7] = 0x40; // ES URL
    CHECK(read().status == Status::unsupported);
    descriptors[7] = 0;
    descriptors[12] = 22; // Extends beyond the enclosing ES descriptor.
    CHECK(read().status == Status::invalid_data);
}

void media_endpoints() {
    // A skippable leading atom moves the file type far beyond the prefix.
    auto prefix = box("zzzz", Bytes(4096));
    append(prefix, box("ftyp", {'i', 's', 'o', '6', 0, 0, 0, 0}));
    const auto start = static_cast<unsigned>(prefix.size() + 8);
    append(prefix, box("mdat", Bytes(72)));
    for (auto ticks : {100u, 120u}) {
        // Nine coded TrueHD AUs in three packets. The final 20 samples
        // are clipped by mdhd, with or without a corresponding stts cut.
        auto stbl = full("stts", 0, 0, words({2, 2, 120, 1, ticks}));
        append(stbl, full("stsc", 0, 0, words({1, 1, 3, 1})));
        append(stbl, full("stsz", 0, 0, words({24, 3})));
        append(stbl, full("stco", 0, 0, words({1, start})));
        auto movie = full("mvhd", 0, 0, words({0, 0, 48000, 340}));
        append(movie, track_box(1, 48000, mlpa, 1, stbl, {}));
        const auto duration = words({340});
        const auto mdhd = std::ranges::search(movie, std::string_view("mdhd"));
        CHECK(!mdhd.empty());
        std::copy(duration.begin(), duration.end(), mdhd.end() + 16);
        auto input = prefix;
        append(input, box("moov", movie));
        const auto file = parse(input, start, start + 72);
        CHECK(file.status == Status::ok && file.tracks.size() == 1);
        const auto& track = file.tracks[0];
        CHECK(track.status == Status::ok && track.media_duration == 340 && track.packets.size() == 3);
        CHECK(track.packets.back().pts == 240 && track.packets.back().duration == ticks);
    }
    // A raw payload containing box names but lacking a valid chain of
    // boundaries has no container signature.
    const Bytes raw{0x0b, 0x77, 1, 0, 'm', 'o', 'o', 'v', 'f', 't', 'y', 'p'};
    CHECK(!recognizes_iso_audio(raw.size(), [&](std::uint64_t offset, std::span<std::uint8_t> out) {
        CHECK(offset + out.size() <= raw.size());
        std::memcpy(out.data(), raw.data() + offset, out.size());
        return true;
    }));
}

void boundaries() {
    const auto standard = tables(16, 1536);
    for (auto bad : {tables(15, 1536), tables(49, 1536), tables(16, 1537), tables(16, 1536, 2),
                     tables(16, 1536, 16, 1u << 24)}) {
        const auto track = one(ec3, bad);
        CHECK(track.status == Status::invalid_data && track.packets.empty());
    }
    for (const auto& extra : {full("stco", 0, 0, words({1, 16})), full("ctts", 0, 0, words({1, 1, 1})),
                              full("ctts", 0, 0, words({1, 2, 0})), full("stss", 0, 0, words({1, 2}))}) {
        auto bad = standard;
        append(bad, extra);
        CHECK(one(ec3, bad).status == Status::invalid_data);
    }
    auto protected_data = standard;
    append(protected_data, full("senc", 0, 0, words({1})));
    auto protected_config = dec3;
    append(protected_config, box("sinf", {}));
    for (const auto& protected_track : {one(ec3, protected_data), one(sound("enca", {}), standard),
                                        one(sound("ec-3", protected_config, 2), standard)}) {
        CHECK(protected_track.status == Status::unsupported && protected_track.encrypted);
        CHECK(protected_track.packets.empty() && protected_track.sample_rate == 48000);
    }
    const auto fast = box("edts", full("elst", 0, 0, words({1, 40, 0, 131072})));
    CHECK(one(ec3, standard, fast).status == Status::unsupported);
    const auto jump = box("edts", full("elst", 0, 0, words({1, 0, 0, 65536})));
    CHECK(one(ec3, standard, jump).status == Status::invalid_data);
    // The final packet can be short. An early short sample would shift
    // all of the timestamps that follow it.
    CHECK(one(ec3, tables(16, 1500)).status == Status::ok);
    CHECK(one(ec3, tables(16, 1500, 16, 2)).status == Status::invalid_data);
    CHECK(read_iso_audio(24, [](auto, auto) { return false; }).status == Status::read_error);
    CHECK(!recognizes_iso_audio(Bytes(7)));
}
} // namespace

int main() {
    interleaved();
    wide_offsets();
    descriptions();
    directory_metadata();
    descriptors();
    media_endpoints();
    boundaries();
}

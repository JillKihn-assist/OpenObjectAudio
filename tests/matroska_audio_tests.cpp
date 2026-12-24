// SPDX-License-Identifier: Apache-2.0
#include "../src/container/matroska_audio.hpp"

#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace {
using std::string;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

string bytes(std::uint64_t value, unsigned width) {
    string out(width, '\0');
    for (auto i = width; i; --i) {
        out[i - 1] = static_cast<char>(value);
        value >>= 8;
    }
    return out;
}

string vint(std::size_t value) {
    return value < 127 ? bytes(0x80 | value, 1) : bytes(0x4000 | value, 2);
}

string field(std::uint32_t id, const string& body) {
    return bytes(id, static_cast<unsigned>(std::bit_width(id) + 7) / 8) + vint(body.size()) + body;
}

string entry(unsigned number, const string& codec, const string& extra = {}, const string& audio = {}) {
    const auto id = bytes(number, 2);
    const auto stream = codec.starts_with("A_")
        ? field(0x83, "\x02") + field(0xe1, field(0xb5, bytes(std::bit_cast<std::uint32_t>(48000.f), 4))
                                       + field(0x9f, "\x06") + audio)
        : field(0x83, codec.starts_with("S_") ? "\x11" : "\x01");
    return field(0xae, field(0xd7, id) + field(0x73c5, id) + field(0x86, codec) + stream + extra);
}

string block(unsigned track, int delta, unsigned flags, const string& frames) {
    return vint(track) + bytes(static_cast<std::uint16_t>(delta), 2) + bytes(flags, 1) + frames;
}

const auto header = field(0x1a45dfa3, field(0x4282, "matroska") + field(0x4287, "\x04") + field(0x4285, "\x02"));
const auto info = field(0x1549a966, field(0x2ad7b1, bytes(500000, 3)));
const auto timestamp = field(0xe7, "\x10");

string movie(const string& blocks, const string& tracks = entry(1, "A_EAC3")) {
    return header + field(0x18538067, info + field(0x1654ae6b, tracks) + field(0x1f43b675, timestamp + blocks));
}

using namespace ooa::container;

AudioFile parse(const string& input) {
    return read_matroska_audio(input.size(), [&](std::uint64_t at, std::span<std::uint8_t> out) {
        check(at <= input.size() && out.size() <= input.size() - at, "read beyond file");
        input.copy(reinterpret_cast<char*>(out.data()), out.size(), at);
        return true;
    });
}

string packet_bytes(const string& input, const AudioTrack& track) {
    string result;
    for (const auto& p : track.packets) {
        result.append(track.packet_prefix.begin(), track.packet_prefix.end());
        result.append(input, p.offset, p.size);
    }
    return result;
}

void directory_and_clocks() {
    const auto coding = field(0x56aa, bytes(1'000'031, 4)) + field(0x536e, "Main") +
                        field(0x22b59c, "eng") + field(0x22b59d, "zh-CN");
    const auto tracks = entry(7, "V_VP8") + entry(300, "A_EAC3", coding) + entry(1, "A_TRUEHD")
                      + entry(9, "A_DTS") + entry(50, "A_AC3") + entry(4, "A_FLAC");
    const auto pre = block(300, -15, 0x80, "first");
    const auto open = bytes(0x1f43b675ff, 5);
    // Both directory and clock appear after the first open Cluster. Void
    // contains bytes that would form a legal-looking Block if resynchronised.
    const auto input = header + field(0xec, "pad") + bytes(0x18538067ff, 5) +
        open + field(0xa3, pre) + timestamp + field(0xa3, block(1, -1, 0, "thd")) +
        field(0xec, field(0xa3, block(300, 1, 0, "bad"))) +
        open + field(0xe7, "\x20") + field(0xa3, block(7, 0, 0, "video")) +
        field(0xa3, block(50, -1, 0, "ac3")) + field(0xa3, block(9, 2, 0, "dts")) +
        field(0xa3, block(300, 2, 0, "last")) + field(0x1654ae6b, tracks) + info;
    const auto file = parse(input);
    check(file.status == Status::ok && file.track_count == 6 && file.tracks.size() == 5, "late audio directory");
    const auto& audio = file.tracks.front();
    check(audio.status == Status::ok && audio.codec == Codec::eac3 && audio.index == 1 && audio.track_id == 300 &&
          audio.timescale == 1'000'000'000 && file.timestamp_scale_ns == 500000 && audio.sample_rate == 48000 &&
          audio.channels == 6 && audio.name == "Main" && audio.language == "zh-CN", "E-AC-3 identity");
    check(audio.packets.size() == 2 && audio.packets[0].pts == -500031 && audio.packets[1].pts == 15'999'969 &&
          audio.packets[0].sync && !audio.packets[1].sync && audio.packets[0].block_offset == input.find(pre) &&
          packet_bytes(input, audio) == "firstlast", "open Cluster offsets and delayed clock");
    check(file.tracks[1].codec == Codec::truehd && packet_bytes(input, file.tracks[1]) == "thd" &&
          file.tracks[2].codec == Codec::dts && packet_bytes(input, file.tracks[2]) == "dts" &&
          file.tracks[3].codec == Codec::ac3 && packet_bytes(input, file.tracks[3]) == "ac3" &&
          file.tracks[4].status == Status::unsupported, "distinct supported and unsupported audio tracks");
}

void metadata() {
    const auto off = field(0x88, bytes(0, 1));
    const auto title = string("\xe9\x9f\xb3\xe8\xbd\xa8 \"A\"\n") + "\xf0\x9f\x8e\xa7";
    const auto tracks = entry(7, "V_VP8", field(0x536e, "Video") + off) +
                        entry(2, "A_PCM/INT/LIT", off + field(0x22b59c, "und"), field(0x6264, "\x10")) +
                        entry(5, "S_TEXT/UTF8", field(0x22b59c, "jpn")) +
                        entry(1, "A_TRUEHD", field(0x536e, title + bytes(0, 2))) +
                        entry(4, "A_OPUS", field(0x63a2, "OpusHead"));
    const auto input = movie(field(0xa3, block(1, 0, 0, "movie")) + field(0xa3, block(7, 0, 0, "video")), tracks);
    const auto file = parse(input);
    check(file.status == Status::ok && file.track_count == 5 && file.tracks.size() == 3 &&
          file.other_tracks.size() == 2, "separate audio indexes and directory metadata");
    const auto& video = file.other_tracks[0];
    const auto& subtitles = file.other_tracks[1];
    check(video.index == 0 && video.track_id == 7 && video.media_type == "video" &&
          video.codec_name == "vp8" && video.name == "Video" && !video.is_default && video.packets.empty() &&
          subtitles.index == 2 && subtitles.media_type == "subtitle" && subtitles.codec_name == "subrip" &&
          subtitles.language == "jpn" && subtitles.is_default, "catalogue includes interleaved non-audio metadata");
    const auto& pcm = file.tracks[0];
    check(pcm.index == 1 && pcm.codec == Codec::unknown && pcm.status == Status::unsupported &&
          pcm.codec_name == "pcm_s16le" && pcm.bit_depth == 16 && pcm.language.empty() && !pcm.is_default &&
          file.tracks[2].index == 4 && file.tracks[2].codec_name == "opus" &&
          file.tracks[2].status == Status::unsupported, "named audio codec without extraction support");
    const auto& selected = file.tracks[1];
    check(selected.index == 3 && selected.name == title && selected.language == "eng" && selected.is_default &&
          packet_bytes(input, selected) == "movie", "UTF-8 label, track defaults and selected coded packets");

    // Malformed labels must never leak into a C string or JSONL output.
    for (const auto& name : {string("\x80"), string("\xc1\x80"), string("\xe0\x80\x80"),
                             string("\xed\xa0\x80"), string("\xf4\x90\x80\x80"), string("\xf0\x9f"),
                             string("bad\0title", 9), string(4097, 'a')}) {
        const auto labels = field(0x536e, name) + field(0x22b59c, "jpn") + field(0x22b59d, "\xff");
        const auto in = movie(field(0xa3, block(1, 0, 0, "data")), entry(1, "A_EAC3", labels));
        const auto dir = parse(in);
        const auto& track = dir.tracks.at(0);
        check(track.status == Status::ok && track.name.empty() && track.language.empty() &&
              packet_bytes(in, track) == "data", "invalid optional text leaves coded audio available");
    }
}

void laces() {
    const auto fixed = block(1, -20, 4, "\x02" "aaBBcc");
    const auto xiph = block(1, 0, 2, "\x02\xff\x01\x03" + string(256, 'a') + "bcdxy");
    // EBML lengths 300, 4, 68, 3: a two-octet -296 followed by a +64
    // (all ones, a valid signed lace difference despite the size marker).
    const auto ebml = block(1, 5, 6, "\x03" + vint(300) + bytes(0x5fff - 296, 2) + "\xff" +
                                       string(300, 'z') + "BEEF" + string(68, 'w') + "end");
    const auto group = [](const string& value, int trim) {
        const auto padding = field(0x75a2, bytes(static_cast<std::uint16_t>(trim), 2));
        const auto body = field(0xa1, value) + field(0x9b, "\x11");
        return field(0xa0, trim < 0 ? padding + body : body + padding + field(0xfb, "\xff"));
    };
    const auto input = movie(group(fixed, -11000) + group(xiph, 32000) + field(0xa3, ebml),
                             entry(1, "A_EAC3", field(0x23e383, bytes(32'000'013, 4))));
    const auto file = parse(input);
    const auto& audio = file.tracks.at(0);
    const auto& p = audio.packets;
    check(audio.status == Status::ok && p.size() == 10 && p[0].pts == -2'000'000 &&
          p[3].pts == 8'000'000 && p[6].pts == 10'500'000, "signed Block times");
    const unsigned expected[] = {2, 2, 2, 256, 3, 2, 300, 4, 68, 3};
    for (unsigned i = 0; i < p.size(); ++i) {
        const auto first = i < 3 ? 0u : i < 6 ? 3u : 6u;
        check(p[i].size == expected[i] && p[i].lace_index == i - first &&
              p[i].lace_count == (first == 6 ? 4 : 3) && p[i].block_offset == p[first].block_offset &&
              p[i].sync == (i < 3), "lace metadata");
        if (i == first) continue;
        check(p[i].offset == p[i - 1].offset + p[i - 1].size &&
              !p[i].pts && !p[i].duration && !p[i].discard_padding_ns, "each Block clock and trim occurs once");
    }
    check(audio.default_duration_ns == 32'000'013 && p[0].duration == 8'500'000 &&
          p[0].discard_padding_ns == -11000 &&
          p[3].duration == 8'500'000 && p[3].discard_padding_ns == 32000 &&
          p[6].duration == 0 && packet_bytes(input, audio) ==
              "aaBBcc" + string(256, 'a') + "bcdxy" + string(300, 'z') + "BEEF" + string(68, 'w') + "end",
          "coded bytes and signed Block timing");

    const auto full = parse(movie(field(0xa3, block(1, 0, 4, "\xff" + string(256, 'a')))));
    const auto& all = full.tracks.at(0).packets;
    check(all.size() == 256 && all.front().lace_count == 256 && all.back().lace_index == 255,
          "the maximum lace count fits the packet fields");
}

void prefixes() {
    const auto prefix = bytes(0x00ff0102, 4);
    const auto compression = field(0x5034, field(0x4254, "\x03") + field(0x4255, prefix));
    const auto strip = field(0x6d80, field(0x6240, compression));
    const auto encrypted = field(0x6d80, field(0x6240, compression + field(0x5035, "")));
    const auto chain = field(0x6d80, field(0x6240, compression) + field(0x6240, field(0x5033, "\x01")));
    const auto input = movie(field(0xa3, block(1, 0, 4, "\x01" "abcd")) +
                             field(0xa3, block(2, 0, 0, "hidden")),
                             entry(1, "A_DTS/LOSSLESS", strip) + entry(2, "A_TRUEHD", encrypted) +
                             entry(3, "A_EAC3", chain));
    const auto file = parse(input);
    const auto& audio = file.tracks.at(0);
    check(audio.codec == Codec::dts && audio.packets.size() == 2 && audio.packets[0].size == 2 &&
          input.substr(audio.packets[1].offset, 2) == "cd" && packet_bytes(input, audio) == prefix + "ab" + prefix + "cd",
          "header stripping restores each lace without changing stored extents");
    check(!audio.encrypted && file.tracks.at(1).status == Status::unsupported && file.tracks[1].encrypted &&
          file.tracks[1].packets.empty() && file.tracks.at(2).status == Status::unsupported &&
          file.tracks[2].encrypted && file.tracks[2].packet_prefix.empty(), "encrypted audio and chained transforms");
}

void invalid_inputs() {
    const auto good = field(0xa3, block(1, 0, 0, "good"));
    const auto other = field(0xa3, block(2, 1, 0, "other"));
    const auto tracks = entry(1, "A_AC3") + entry(2, "A_EAC3");
    for (const auto& bad : {block(1, 0, 4, "\x02" "abcd"), block(1, 0, 4, string(1, 0) + "a"),
                            block(1, 0, 2, "\x01\xff"), block(1, 0, 2, "\x01\x02" "ab"),
                            block(1, 0, 6, "\x02\x81\xbe" "ab"), block(1, 0, 6, "\x01\x85" "abc")}) {
        const auto input = movie(good + field(0xa3, bad) + other + good, tracks);
        const auto file = parse(input);
        check(file.status == Status::ok && file.tracks.at(0).status == Status::invalid_data &&
              file.tracks[0].error_offset == input.find(bad) && packet_bytes(input, file.tracks[0]) == "good" &&
              packet_bytes(input, file.tracks.at(1)) == "other",
              "a failed lace ends one track at the last complete Block");
    }
    const auto pad = field(0x75a2, "\x01");
    const auto body = field(0xa1, block(1, 0, 0, "sound"));
    const auto duplicate = field(0x56aa, "\x02");
    const auto invalid = [](const string& input) {
        const auto file = parse(input);
        check(file.status == Status::invalid_data && file.tracks.empty(), "ambiguous or incomplete document");
    };
    invalid(movie(good + field(0xa0, pad + body + pad)));
    invalid(movie(good + field(0xa0, body + body)));
    invalid(movie(good + timestamp));
    invalid(movie(good + other));
    invalid(movie(good, entry(1, "A_EAC3", field(0x88, "\x02"))));
    invalid(movie(good, entry(1, "A_EAC3", field(0x88, "\x01") + field(0x88, "\x01"))));
    invalid(movie(good, entry(1, "A_EAC3", field(0x23e383, bytes(0, 1)))));
    invalid(movie(good, entry(1, "A_EAC3", field(0x23e383, bytes(UINT64_MAX, 8)))));
    invalid(movie(good, entry(1, "A_EAC3", {}, field(0x6264, bytes(0, 1)))));
    invalid(movie(good, entry(1, "A_EAC3", {}, field(0x6264, bytes(1, 9)))));
    invalid(movie(good, entry(1, string("A_EAC3\0bad", 10))));
    invalid(movie(good + field(0xa3, vint(2) + "\x01"), entry(1, "A_EAC3") + entry(2, "V_VP8")));
    invalid(movie(good, entry(1, "A_EAC3", duplicate + duplicate)));
    invalid(movie(good, entry(1, "A_EAC3") + entry(1, "A_DTS")));
    invalid(movie(good + bytes(0xff80, 2)));
    invalid(movie(good + bytes(0xa3ff, 2)));
    invalid(movie(good + bytes(0xa380, 2)));
    const auto disabled = parse(movie(field(0xa3, block(1, 0, 4, "\x01" "ab")),
                                      entry(1, "A_AC3", field(0x9c, bytes(0, 1)))));
    check(disabled.tracks.at(0).status == Status::invalid_data, "track disabled lacing");
    const auto scaled = parse(movie(good, entry(1, "A_EAC3",
                              field(0x23314f, bytes(std::bit_cast<std::uint32_t>(0.5f), 4)))));
    check(scaled.tracks.at(0).status == Status::unsupported && scaled.tracks[0].packets.empty(),
          "fractional track clock cannot be mistaken for a standard clock");
    const auto overflow = parse(movie(good, entry(1, "A_TRUEHD", field(0x56aa, bytes(INT64_MAX, 8)))));
    check(overflow.tracks.at(0).packets.at(0).pts == 8'000'000 - INT64_MAX, "maximum representable delay");
    const auto underflow = parse(movie(field(0xa3, block(1, -17, 0, "sound")),
                                       entry(1, "A_TRUEHD", field(0x56aa, bytes(INT64_MAX, 8)))));
    check(underflow.tracks.at(0).status == Status::invalid_data, "negative PTS minus delay would overflow");
    auto truncated = movie(good + good);
    truncated.pop_back();
    invalid(truncated);
    check(parse("RIFF").status == Status::not_matroska, "non-EBML probe");
    check(read_matroska_audio(100, [](auto, auto) { return false; }).status == Status::read_error, "read error");
}

void oversized_last_lace() {
    // The first lace is small enough to deliver. Its companion exceeds the
    // per-packet limit. Neither may enter a sequential reader's valid prefix.
    const auto lead = header + bytes(0x18538067ff, 5) + info + field(0x1654ae6b, entry(1, "A_AC3")) +
                      bytes(0x1f43b675ff, 5) + timestamp + field(0xa3, block(1, 0, 0, "good"));
    const auto partial = block(1, 64, 2, "\x01\x01X");
    const auto length = partial.size() + matroska::packet_byte_limit + 1;
    const auto head = lead + bytes(0xa3, 1) + bytes(0x10000000 | length, 4);
    const auto input = head + partial;
    const auto file = read_matroska_audio(head.size() + length, [&](std::uint64_t at, std::span<std::uint8_t> out) {
        if (at != 0 || out.size() < input.size()) return false;
        input.copy(reinterpret_cast<char*>(out.data()), input.size());
        return true;
    });
    const auto& track = file.tracks.at(0);
    check(track.status == Status::unsupported && track.error_offset == head.size() &&
          packet_bytes(input, track) == "good", "prefix contains whole Blocks only");
}

void sparse_movie() {
    // A large unselected Void places a small coded frame above 4 GiB.
    const auto front = header + bytes(0x18538067ff, 5) + info + field(0x1654ae6b, entry(1, "A_DTS")) +
                       bytes(0xec, 1) + bytes(0x0900000000, 5);
    const auto tail = field(0x1f43b675, timestamp + field(0xa3, block(1, 0, 0, "dts")));
    const auto offset = front.size() + (std::uint64_t{1} << 32);
    const auto size = offset + tail.size();
    const auto file = read_matroska_audio(size, [&](std::uint64_t at, std::span<std::uint8_t> out) {
        if (at == 0 && out.size() >= front.size()) front.copy(reinterpret_cast<char*>(out.data()), front.size());
        else if (at == offset && out.size() == tail.size()) tail.copy(reinterpret_cast<char*>(out.data()), tail.size());
        else return false;
        return true;
    });
    check(file.tracks.at(0).packets.at(0).offset == size - 3, "64-bit physical packet offset");
}
} // namespace

int main() {
    directory_and_clocks();
    metadata();
    laces();
    prefixes();
    invalid_inputs();
    oversized_last_lace();
    sparse_movie();
}

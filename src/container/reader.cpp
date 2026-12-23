// SPDX-License-Identifier: Apache-2.0
#include "reader.hpp"
#include "iso_audio.hpp"
#include "matroska_audio.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>

namespace ooa::container {
namespace {
void check(const Result& result) {
    if (result.status != Status::ok)
        throw std::runtime_error(result.message + " at byte " + std::to_string(result.error_offset));
}
bool read_at(std::istream& input, std::uint64_t offset, std::span<std::uint8_t> bytes) {
    input.seekg(static_cast<std::streamoff>(offset));
    return static_cast<bool>(input.read(reinterpret_cast<char*>(bytes.data()),
                                          static_cast<std::streamsize>(bytes.size())));
}

enum class Kind { other, mkv, mp4 };

Kind detect(std::uint64_t size, const ReadAt& read) {
    std::array<std::uint8_t, 4> head;
    if (size < head.size()) return Kind::other;
    if (!read(0, head)) throw std::runtime_error("cannot read input header");
    if (recognizes_matroska(head)) return Kind::mkv;
    return recognizes_iso_audio(size, read) ? Kind::mp4 : Kind::other;
}
}

bool Reader::recognizes(std::istream& input) {
    const auto state = input.rdstate();
    const auto start = input.tellg();
    if (start < 0) {
        input.clear(state);
        return false;
    }
    input.seekg(0, std::ios::end);
    const auto end = input.tellg();
    const bool match = end >= 0 && detect(static_cast<std::uint64_t>(end),
        [&](auto offset, auto bytes) { return read_at(input, offset, bytes); }) != Kind::other;
    input.clear();
    if (!input.seekg(start)) throw std::runtime_error("cannot rewind input");
    return match;
}

Reader::Reader(std::istream& input, std::uint64_t size) : input_(input) {
    const ReadAt read = [this](auto offset, auto bytes) { return read_at(input_, offset, bytes); };
    switch (detect(size, read)) {
    case Kind::mkv: file = read_matroska_audio(size, read); break;
    case Kind::mp4: file = read_iso_audio(size, read); break;
    case Kind::other:
        input_.seekg(0);
        return;
    }
    check(*file);
}

AudioTrack& Reader::select(std::optional<std::uint32_t> index, std::initializer_list<Codec> codecs) {
    if (!file) throw std::runtime_error("expected a Matroska or ISO base media file");
    if (index && *index >= file->track_count)
        throw std::runtime_error("stream index is outside the input");
    AudioTrack* selected{};
    for (auto& track : file->tracks) {
        if (index && track.index != *index) continue;
        if (std::ranges::find(codecs, track.codec) == codecs.end()) {
            if (index) throw std::runtime_error("unsupported audio codec for stream " +
                                                std::to_string(*index) + ": " + track.sample_entry);
            continue;
        }
        if (selected) throw std::runtime_error("multiple matching audio tracks, select one with --stream N");
        selected = &track;
    }
    if (!selected) throw std::runtime_error(index ? "selected stream is not audio" : "no matching audio track");
    check(*selected);
    return *selected;
}

void Reader::packet(const AudioTrack& track, const Packet& packet, std::vector<std::uint8_t>& output, bool append) {
    if (!append) output.clear();
    const auto start = output.size();
    const auto prefix = track.packet_prefix.size();
    output.resize(start + prefix + packet.size);
    std::ranges::copy(track.packet_prefix, output.begin() + static_cast<std::ptrdiff_t>(start));
    if (!read_at(input_, packet.offset, std::span(output).subspan(start + prefix)))
        throw std::runtime_error("cannot read packet at byte " + std::to_string(packet.offset));
}

} // namespace ooa::container

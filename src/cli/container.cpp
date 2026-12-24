// SPDX-License-Identifier: Apache-2.0
#include "../container/reader.hpp"
#include "wave.hpp"

#include <charconv>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace cli {
namespace {
using namespace ooa::container;

// Directory strings are UTF-8. Escape JSON control characters, including line breaks.
void text(std::string_view value) {
    if (value.empty()) {
        std::cout << "null";
        return;
    }
    std::cout << '"';
    for (const auto byte : value) {
        const auto c = static_cast<unsigned char>(byte);
        if (c < 0x20) {
            constexpr char digits[] = "0123456789abcdef";
            std::cout << "\\u00" << digits[c >> 4] << digits[c & 15];
        } else {
            if (byte == '\\' || byte == '"') std::cout << '\\';
            std::cout << byte;
        }
    }
    std::cout << '"';
}

void describe(const AudioTrack& track) {
    const char* codec = codec_name(track);
    const auto declared = track.declared_channels.value_or(track.channels);
    std::cout << R"({"type":"track","media_type":"audio","stream":)" << track.index
              << R"(,"track_id":)" << track.track_id << R"(,"codec":)";
    text(codec ? codec : "");
    std::cout << R"(,"title":)";
    text(track.name);
    std::cout << R"(,"language":)";
    text(track.language);
    std::cout << R"(,"default":)" << (track.is_default ? "true" : "false")
              << R"(,"sample_rate":)" << (track.sample_rate ? std::to_string(track.sample_rate) : "null")
              << R"(,"declared_channels":)" << (declared ? std::to_string(declared) : "null")
              << R"(,"packets":)" << track.packets.size()
              << R"(,"extractable":)" << (track.codec != Codec::unknown && track.status == Status::ok ? "true" : "false");
    if (track.status != Status::ok) {
        std::cout << R"(,"error":)";
        text(track.message);
    }
    std::cout << "}\n";
}

void extract(Reader& reader, const AudioTrack& track, const std::filesystem::path& destination) {
    Outputs output(destination, false);
    std::ofstream stream(output.stage(destination), std::ios::binary);
    std::vector<std::uint8_t> bytes;
    std::uint64_t total = 0;
    for (const auto& packet : track.packets) {
        reader.packet(track, packet, bytes);
        stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!stream) throw std::runtime_error("cannot write elementary stream");
        total += bytes.size();
    }
    stream.close();
    if (!stream) throw std::runtime_error("cannot finalize elementary stream");
    output.publish();
    std::cout << R"({"type":"extract","stream":)" << track.index << R"(,"codec":")" << codec_name(track)
              << R"(","packets":)" << track.packets.size() << R"(,"bytes":)" << total << "}\n";
}
} // namespace

int container_command(int argc, char** argv) try {
    const bool listing = std::string_view(argv[1]) == "tracks";
    const auto usage = listing ? "Usage: ooa tracks INPUT\n"
        : "Usage: ooa extract INPUT [--stream N] -o OUTPUT\n"
          "Writes all coded packets in order, before playback edits and padding removal.\n";
    std::optional<std::uint32_t> index;
    std::filesystem::path source, output;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << usage;
            return 0;
        }
        if (!listing && !index && arg == "--stream" && i + 1 < argc) {
            const std::string_view number = argv[++i];
            const auto end = number.data() + number.size();
            const auto [ptr, error] = std::from_chars(number.data(), end, index.emplace());
            if (error != std::errc{} || ptr != end) throw std::invalid_argument("invalid stream index");
        } else if (!listing && output.empty() && (arg == "-o" || arg == "--output") && i + 1 < argc) {
            output = argv[++i];
        } else if (!arg.starts_with('-') && source.empty()) {
            source = argv[i];
        } else throw std::invalid_argument(usage);
    }
    if (source.empty() || (!listing && output.empty())) throw std::invalid_argument(usage);
    std::ifstream input(source, std::ios::binary | std::ios::ate);
    if (!input || input.tellg() < 0) throw std::runtime_error("cannot open input");
    Reader reader(input, static_cast<std::uint64_t>(input.tellg()));
    if (listing) {
        if (!reader.file) throw std::runtime_error("expected Matroska, MP4 or MOV input");
        for (const auto& track : reader.file->tracks) describe(track);
    } else {
        extract(reader, reader.select(index, {Codec::ac3, Codec::eac3, Codec::truehd, Codec::dts}), output);
    }
    return 0;
} catch (const std::invalid_argument& error) {
    std::cerr << error.what() << '\n';
    return 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
} // namespace cli

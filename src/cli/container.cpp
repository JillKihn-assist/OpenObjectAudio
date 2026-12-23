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

const char* name(Codec codec) {
    switch (codec) {
    case Codec::ac3: return "ac3";
    case Codec::eac3: return "eac3";
    case Codec::truehd: return "truehd";
    case Codec::dts: return "dts";
    default: return nullptr;
    }
}

// Matroska titles can contain quotes and line breaks. Invalid text must
// not break the JSONL record or affect selection of the encoded audio.
void text(std::string_view value) {
    if (value.empty()) {
        std::cout << "null";
        return;
    }
    std::cout << '"';
    while (!value.empty()) {
        const auto c = static_cast<unsigned char>(value.front());
        if (c < 0x80) {
            if (c < 0x20) {
                constexpr char digits[] = "0123456789abcdef";
                std::cout << "\\u00" << digits[c >> 4] << digits[c & 15];
            } else {
                if (c == '\\' || c == '"') std::cout << '\\';
                std::cout << value.front();
            }
            value.remove_prefix(1);
            continue;
        }
        const unsigned width = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        bool valid = c >= 0xc2 && c <= 0xf4 && width <= value.size();
        for (unsigned i = 1; valid && i < width; ++i)
            valid = (value[i] & 0xc0) == 0x80;
        if (valid) {
            const auto next = static_cast<unsigned char>(value[1]);
            valid = !((c == 0xe0 && next < 0xa0) || (c == 0xed && next > 0x9f) ||
                      (c == 0xf0 && next < 0x90) || (c == 0xf4 && next > 0x8f));
        }
        std::cout << (valid ? value.substr(0, width) : std::string_view("\\ufffd"));
        value.remove_prefix(valid ? width : 1);
    }
    std::cout << '"';
}

void describe(const AudioTrack& track) {
    const char* codec = name(track.codec);
    std::cout << R"({"type":"track","media_type":"audio","stream":)" << track.index
              << R"(,"track_id":)" << track.track_id << R"(,"codec":)";
    text(codec ? codec : "");
    std::cout << R"(,"title":)";
    text(track.name);
    std::cout << R"(,"language":)";
    text(track.language);
    std::cout << R"(,"sample_rate":)" << (track.sample_rate ? std::to_string(track.sample_rate) : "null")
              << R"(,"declared_channels":)" << (track.channels ? std::to_string(track.channels) : "null")
              << R"(,"packets":)" << track.packets.size()
              << R"(,"extractable":)" << (codec && track.status == Status::ok ? "true" : "false");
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
    std::cout << R"({"type":"extract","stream":)" << track.index << R"(,"codec":")" << name(track.codec)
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

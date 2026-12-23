// SPDX-License-Identifier: Apache-2.0
#include "../src/cli/wave_input.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

std::string le(std::uint64_t value, unsigned width = 4) {
    std::string bytes;
    for (unsigned i = 0; i < width; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
    return bytes;
}

std::string chunk(const std::string& id, const std::string& bytes, bool sentinel = false) {
    return id + le(sentinel ? UINT32_MAX : bytes.size()) + bytes + std::string(bytes.size() % 2, '\0');
}

std::string riff(const std::string& chunks) {
    return "RIFF" + le(4 + chunks.size()) + "WAVE" + chunks;
}

std::string read_fixture(const char* path) {
    std::ifstream input(path, std::ios::binary);
    CHECK(input.good());
    return {std::istreambuf_iterator<char>(input), {}};
}

struct Fixture {
    fs::path directory = fs::temp_directory_path() / ("ooa-wave-" + std::to_string(std::random_device{}()));
    Fixture() { CHECK(fs::create_directory(directory)); }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(directory, ec);
    }

    std::ifstream open(const std::string& bytes) const {
        const auto path = directory / "input.wav";
        std::ofstream out(path, std::ios::binary);
        out << bytes;
        out.close();
        CHECK(out.good());
        return std::ifstream(path, std::ios::binary);
    }

    void accepts(const std::string& bytes, const std::string& audio) const {
        auto input = open(bytes);
        const auto range = cli::wave_audio_range(input);
        CHECK(input.tellg() == 0);
        CHECK(range && range->second == audio.size());
        input.seekg(static_cast<std::streamoff>(range->first));
        std::string actual(audio.size(), '\0');
        input.read(actual.data(), static_cast<std::streamsize>(actual.size()));
        CHECK(input.good() && actual == audio);
    }

    void rejects(const std::string& bytes) const {
        auto input = open(bytes);
        try {
            cli::wave_audio_range(input);
        } catch (const std::runtime_error&) {
            CHECK(input.tellg() == 0);
            return;
        }
        throw std::runtime_error("accepted a malformed or unsupported WAVE");
    }
};

void exercise(const std::string& ac3, const std::string& eac3) {
    Fixture file;
    for (const auto& raw : {ac3, eac3, ac3.substr(0, 2), "RIFF" + le(4) + "AVI "}) {
        auto input = file.open(raw);
        CHECK(!cli::wave_audio_range(input));
        CHECK(input.tellg() == 0);
    }

    const auto mono = le(1, 2) + le(48000);
    const auto format = chunk("fmt ", le(0x2000, 2) + mono + le(4000) + le(3840, 2) + le(16, 2) + le(0, 2));
    const auto audio = ac3 + ac3 + ac3 + ac3;
    const auto data = chunk("data", audio);
    const auto body = format + chunk("fact", le(6144)) + data;
    file.accepts(riff(body + chunk("JUNK", "abc")) + data, audio);

    auto ext = le(0xfffe, 2) + mono + le(39375) + le(2, 2) + le(16, 2) + le(22, 2) + le(16, 2) + le(4)
        + "\xaf\x87\xfb\xa7\x02\x2d\xfb\x42\xa4\xd4\x05\xcd\x93\x84\x3b\xdd";
    const auto compressed = chunk("data", eac3);
    file.accepts(riff(chunk("JUNK", "x") + chunk("fmt ", ext) + compressed), eac3);
    ext.back() ^= 1;
    file.rejects(riff(chunk("fmt ", ext) + compressed));
    file.rejects(riff(chunk("fmt ", ext.substr(0, 39)) + compressed));
    const auto pcm = le(1, 2) + mono + le(96000) + le(2, 2) + le(16, 2);
    file.rejects(riff(chunk("fmt ", pcm) + data));
    file.rejects(riff(body + format));
    file.rejects(riff(body + data));
    auto truncated = riff(body);
    truncated.pop_back();
    file.rejects(truncated);
    file.rejects(riff(body + "JUNK" + le(1) + "x"));
    file.rejects(riff(format) + data);

    const auto tail = chunk("JUNK", "abc", true) + format + chunk("data", ac3, true);
    const auto rf64 = "RF64" + le(UINT32_MAX) + "WAVE";
    const auto ds = le(4 + 48 + tail.size(), 8) + le(ac3.size(), 8) + le(1536, 8) + le(1) + "JUNK";
    file.accepts(rf64 + chunk("ds64", ds + le(3, 8)) + tail, ac3);
    file.rejects(rf64 + tail);
    file.rejects(rf64 + chunk("ds64", ds) + tail);
    file.rejects(rf64 + chunk("ds64", ds + le(UINT64_MAX, 8)) + tail);
    auto oversized = ds;
    oversized.replace(0, 8, le(UINT64_MAX, 8));
    file.rejects(rf64 + chunk("ds64", oversized + le(3, 8)) + tail);
}
} // namespace

int main(int argc, char** argv) {
    try {
        CHECK(argc == 3);
        exercise(read_fixture(argv[1]), read_fixture(argv[2]));
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

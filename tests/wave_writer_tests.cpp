// SPDX-License-Identifier: Apache-2.0
#include "../src/cli/wave.hpp"
#include <ooa/ooa.h>
#include <array>
#include <bit>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
namespace fs = std::filesystem;

void check(bool ok, const char *reason) {
    if (!ok) throw std::runtime_error(reason);
}

uint64_t read_le(std::istream &file, unsigned bytes) {
    uint64_t result{};
    for (unsigned i = 0; i < bytes; ++i) result |= static_cast<uint64_t>(file.get()) << (i * 8);
    return result;
}

std::ifstream audio(const fs::path &path, uint32_t rate, uint32_t channels, uint32_t mask, uint64_t frames) {
    std::ifstream file(path, std::ios::binary);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    const auto expect = [&](std::string_view id) {
        char text[4];
        file.read(text, 4);
        check(std::string_view(text, 4) == id, "unexpected WAVE chunk");
    };
    const auto size = fs::file_size(path);
    const auto bytes = frames * channels * 4;
    const bool rf64 = size - 8 > UINT32_MAX;
    expect(rf64 ? "RF64" : "RIFF");
    check(read_le(file, 4) == (rf64 ? UINT32_MAX : size - 8), "RIFF size");
    expect("WAVE");
    if (rf64) {
        expect("ds64");
        check(read_le(file, 4) == 28 && read_le(file, 8) == size - 8 && read_le(file, 8) == bytes &&
              read_le(file, 8) == frames && read_le(file, 4) == 0, "RF64 sample or byte count");
    }
    expect("fmt ");
    const auto fmt = read_le(file, 4);
    const auto tag = read_le(file, 2);
    check(read_le(file, 2) == channels && read_le(file, 4) == rate && read_le(file, 4) == rate * channels * 4 &&
          read_le(file, 2) == 4 * channels && read_le(file, 2) == 32, "PCM channel stride or rate");
    if (fmt == 40) {
        check(tag == 0xfffe && read_le(file, 2) == 22 && read_le(file, 2) == 32 && read_le(file, 4) == mask,
              "WAVE extensible format");
        check(read_le(file, 8) == 0x0010000000000003 && read_le(file, 8) == 0x719b3800aa000080, "float GUID");
    } else {
        check(fmt == 18 && tag == 3 && !mask && rate <= 48000 && read_le(file, 2) == 0, "plain float format");
    }
    if (!rf64) {
        expect("JUNK");
        file.ignore(static_cast<std::streamsize>(read_le(file, 4)));
    }
    expect("fact");
    check(read_le(file, 4) == 4 && read_le(file, 4) == (rf64 ? UINT32_MAX : frames), "fact sample count");
    expect("data");
    check(read_le(file, 4) == (rf64 ? UINT32_MAX : bytes) &&
          static_cast<uint64_t>(file.tellg()) + bytes == size, "WAVE payload length");
    return file;
}

void interleaved(const fs::path &path) {
    constexpr unsigned channels = 6, frames = 5471;
    const auto mask = cli::ordered_mask({OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE,
                                         OOA_LFE, OOA_SIDE_LEFT, OOA_SIDE_RIGHT});
    check(mask == 0x60f, "5.1 speaker mask");
    std::vector<float> source((frames + 3) * channels);
    for (unsigned i = 0; i < source.size(); ++i) source[i] = static_cast<float>(i) / 8 - 100;
    source[3 * channels] = -0.0f;
    std::array<cli::Plane, channels> planes;
    for (unsigned i = 0; i < channels; ++i) planes[i] = {source.data() + i, channels};
    cli::WaveFile wave(path, 48000, channels, mask);
    wave.append(planes, 3, frames);
    wave.close();
    auto file = audio(path, 48000, channels, mask, frames);
    for (size_t i = 3 * channels; i < source.size(); ++i)
        check(read_le(file, 4) == std::bit_cast<uint32_t>(source[i]), "strided float sample");
}

void edits(const fs::path &path) {
    // A later clip arrives first. Both empty edits and the final write are
    // shorter than the complete file.
    const float values[]{0.25f, -4.5f, 0.75f, -1.25f};
    const cli::Plane planes[]{{values, 1}};
    cli::WaveFile wave(path, 44100, 1, 4);
    wave.position(4);
    wave.append(planes, 2, 2);
    wave.silence(1);
    wave.position(2);
    wave.silence(2);
    wave.position(0);
    wave.append(planes, 0, 2);
    wave.close();
    check(wave.samples() == 7, "edited sample count");
    auto file = audio(path, 44100, 1, 0, 7);
    for (const float x : {0.25f, -4.5f, 0.0f, 0.0f, 0.75f, -1.25f, 0.0f})
        check(read_le(file, 4) == std::bit_cast<uint32_t>(x), "out-of-order media edit");
}

void empty(const fs::path &path) {
    const auto mask = cli::ordered_mask({OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                         OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT});
    check(!mask, "side-before-rear order cannot use a WAVE mask");
    cli::WaveFile wave(path, 96000, 8, mask);
    wave.close();
    audio(path, 96000, 8, 0, 0);
}

#if defined(__unix__) || defined(__APPLE__)
void sparse(const fs::path &path) {
    // The RIFF size overflows before the data length does. The last case
    // also needs the high word of the sample count.
    constexpr int64_t last_riff = (UINT32_MAX - 86) / 4;
    for (const int64_t frames : {last_riff, last_riff + 1, (int64_t{1} << 32) + 7}) {
        const float value = 7.25f;
        const cli::Plane planes[]{{&value, 0}};
        cli::WaveFile wave(path, 48000, 1, 0);
        wave.silence(frames - 1);
        wave.append(planes, 0, 1);
        wave.close();
        auto file = audio(path, 48000, 1, 0, frames);
        file.seekg(-8, std::ios::end);
        check(read_le(file, 4) == 0 && read_le(file, 4) == std::bit_cast<uint32_t>(value),
              "64-bit media position");
    }
}
#endif
} // namespace

int main() try {
    const auto destination = fs::temp_directory_path() / "ooa-wave-writer.wav";
    cli::Outputs batch(destination, true);
    const auto path = batch.stage(destination);
    interleaved(path);
    edits(path);
    empty(path);
#if defined(__unix__) || defined(__APPLE__)
    sparse(path);
#endif
    const auto before = fs::file_size(path);
    fs::path abandoned;
    bool rejected = false;
    {
        cli::Outputs failed(path, true);
        abandoned = failed.stage(path);
        cli::WaveFile wave(abandoned, 48000, 2, 3);
        try {
            wave.silence(INT64_MAX);
        } catch (const std::runtime_error &) {
            rejected = true;
        }
    }
    check(rejected && !fs::exists(abandoned) && fs::file_size(path) == before, "failed output cleanup");
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

namespace cli {
std::string utf8_path(const std::filesystem::path &path);

struct Plane {
    const float *data;
    uint32_t stride;
};
uint64_t ordered_mask(const std::vector<uint32_t> &roles);
class WaveFile {
  public:
    WaveFile(const std::filesystem::path &, int rate, int channels, uint64_t ordered_wave_mask);
    WaveFile(const WaveFile &) = delete;
    void append(std::span<const Plane> planes, uint32_t offset, uint32_t count);
    // Movie edits may place a later decoded range before an earlier one.
    // Destinations must partition [0, samples()) when writing completes.
    void position(int64_t sample);
    void silence(int64_t count);
    void close();
    int64_t samples() const { return written_; }

  private:
    std::ofstream file_;
    std::vector<char> pcm_;
    uint32_t rate_, channels_, mask_, frame_bytes_;
    int64_t data_start_, limit_;
    int64_t written_{}, cursor_{};

    void check_count(int64_t count) const;
};

// Files remain private until the decoder, renderer and all trailers succeed.
class Outputs {
  public:
    explicit Outputs(const std::filesystem::path &first, bool overwrite);
    ~Outputs();
    std::filesystem::path stage(const std::filesystem::path &final);
    void publish();

  private:
    std::filesystem::path directory_;
    std::vector<std::filesystem::path> finals_;
    bool overwrite_;
};
} // namespace cli

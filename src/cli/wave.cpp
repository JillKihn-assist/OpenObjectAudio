// SPDX-License-Identifier: Apache-2.0
#include "wave.hpp"
#include <ooa/ooa.h>
#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <random>
#include <stdexcept>
#include <utility>

namespace cli {
namespace fs = std::filesystem;

std::string utf8_path(const fs::path &path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char *>(text.data()), text.size()};
}

namespace {
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
// RIFF form, ds64/JUNK, fmt chunk header, fact and data chunk header.
constexpr int64_t fixed_header_bytes = 12 + 36 + 8 + 12 + 8;

void little_endian(char *dest, uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) {
        dest[i] = static_cast<char>(value & 0xff);
        value >>= 8;
    }
}
} // namespace

uint64_t ordered_mask(const std::vector<uint32_t> &roles) {
    // WAVEFORMATEXTENSIBLE assigns interleaved columns to the set bits from
    // low to high. Preserve the host's order even when it requires a zero mask.
    static constexpr std::array<uint32_t, 18> order{
        OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE, OOA_REAR_LEFT, OOA_REAR_RIGHT,
        OOA_FRONT_LEFT_OF_CENTRE, OOA_FRONT_RIGHT_OF_CENTRE, OOA_BACK_CENTRE,
        OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_TOP_CENTRE,
        OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_CENTRE, OOA_TOP_FRONT_RIGHT,
        OOA_TOP_REAR_LEFT, OOA_TOP_REAR_CENTRE, OOA_TOP_REAR_RIGHT};
    uint32_t mask = 0;
    size_t bit = 0;
    for (const auto role : roles) {
        while (bit != order.size() && order[bit] != role) ++bit;
        if (bit == order.size()) return 0;
        mask |= 1u << bit++;
    }
    return mask;
}

WaveFile::WaveFile(const fs::path &path, int rate, int channels, uint64_t mask) {
    if (channels <= 0 || channels > UINT16_MAX / 4 || rate <= 0 ||
        static_cast<uint64_t>(rate) * channels * 4 > UINT32_MAX ||
        mask > UINT32_MAX || (mask && std::popcount(mask) != channels))
        throw std::runtime_error("invalid WAVE output format");
    rate_ = rate;
    channels_ = channels;
    frame_bytes_ = channels_ * 4;
    mask_ = static_cast<uint32_t>(mask);
    // Reserve the same space for fmt + JUNK and ds64 + fmt so the choice
    // between RIFF and RF64 can be made once the timeline is complete.
    const bool extended = rate > 48000 || (mask && mask != 4 && mask != 3);
    data_start_ = fixed_header_bytes + (extended ? 40 : 18);
    limit_ = (INT64_MAX - data_start_) / frame_bytes_;
    file_.open(path, std::ios::binary | std::ios::trunc);
    if (!file_) throw std::runtime_error("cannot open WAVE output: " + utf8_path(path));
    position(0);
}

void WaveFile::position(int64_t sample) {
    if (sample < 0 || sample > limit_) throw std::runtime_error("WAVE edit exceeds file size");
    if (!file_.seekp(data_start_ + frame_bytes_ * sample))
        throw std::runtime_error("cannot position WAVE edit");
    cursor_ = sample;
}

void WaveFile::check_count(int64_t count) const {
    if (count < 0 || count > limit_ - std::max(cursor_, written_))
        throw std::runtime_error("WAVE block exceeds file size");
}

void WaveFile::silence(int64_t count) {
    if (!count) return;
    check_count(count);
    // Edits partition a new file. Writing just the last byte also extends
    // the file when a long empty edit ends the output.
    file_.seekp(data_start_ + frame_bytes_ * (cursor_ + count) - 1);
    if (!file_.put('\0')) throw std::runtime_error("cannot write WAVE silence");
    written_ += count;
    cursor_ += count;
}

void WaveFile::append(std::span<const Plane> planes, uint32_t offset, uint32_t count) {
    if (!count) return;
    if (planes.size() != channels_) throw std::runtime_error("WAVE channel count mismatch");
    check_count(count);
    const auto capacity = std::min(count, 65536u / frame_bytes_);
    pcm_.resize(capacity * frame_bytes_);
    size_t first = offset;
    for (auto left = count; left;) {
        const auto frames = std::min(left, capacity);
        char *dest = pcm_.data();
        for (uint32_t i = 0; i < frames; ++i) {
            for (const auto &plane : planes) {
                const auto bits = std::bit_cast<uint32_t>(plane.data[(first + i) * plane.stride]);
                little_endian(dest, bits, 4);
                dest += 4;
            }
        }
        if (!file_.write(pcm_.data(), frames * frame_bytes_))
            throw std::runtime_error("cannot write WAVE samples");
        first += frames;
        left -= frames;
    }
    written_ += count;
    cursor_ += count;
}

void WaveFile::close() {
    const auto data_bytes = written_ * frame_bytes_;
    const auto riff_bytes = data_start_ - 8 + data_bytes;
    const bool rf64 = riff_bytes > UINT32_MAX;
    const auto fmt_size = data_start_ - fixed_header_bytes;
    const auto put = [&](uint64_t value, unsigned width) {
        char bytes[8];
        little_endian(bytes, value, width);
        file_.write(bytes, width);
    };
    if (!file_.seekp(0)) throw std::runtime_error("cannot flush WAVE samples");
    file_.write(rf64 ? "RF64" : "RIFF", 4);
    put(rf64 ? UINT32_MAX : riff_bytes, 4);
    file_.write("WAVE", 4);
    if (rf64) {
        file_.write("ds64", 4);
        put(28, 4);
        put(riff_bytes, 8);
        put(data_bytes, 8);
        put(written_, 8);
        put(0, 4);
    }
    file_.write("fmt ", 4);
    put(fmt_size, 4);
    put(fmt_size == 40 ? 0xfffe : 3, 2);
    put(channels_, 2);
    put(rate_, 4);
    put(rate_ * frame_bytes_, 4);
    put(frame_bytes_, 2);
    put(32, 2);
    put(fmt_size - 18, 2);
    if (fmt_size == 40) {
        put(32, 2);
        put(mask_, 4);
        // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
        file_.write("\x03\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71", 16);
    }
    if (!rf64) {
        file_.write("JUNK", 4);
        put(28, 4);
        constexpr char reserved[28]{};
        file_.write(reserved, sizeof reserved);
    }
    file_.write("fact", 4);
    put(4, 4);
    put(rf64 ? UINT32_MAX : written_, 4);
    file_.write("data", 4);
    put(rf64 ? UINT32_MAX : data_bytes, 4);
    file_.close();
    if (!file_) throw std::runtime_error("cannot finalize WAVE output");
}

Outputs::Outputs(const fs::path &first, bool overwrite) : overwrite_(overwrite) {
    const auto parent = fs::absolute(first).parent_path();
    std::random_device rng;
    do {
        directory_ = parent / (".ooa-" + std::to_string(rng()) + "-" + std::to_string(rng()));
    } while (!fs::create_directory(directory_));
}
Outputs::~Outputs() {
    std::error_code ec;
    if (!directory_.empty()) fs::remove_all(directory_, ec);
}
fs::path Outputs::stage(const fs::path &path) {
    const auto final = fs::absolute(path);
    if (fs::exists(fs::symlink_status(final)) &&
        (!overwrite_ || !fs::is_regular_file(fs::symlink_status(final))))
        throw std::runtime_error("output exists: " + utf8_path(final));
    auto staged = directory_ / std::to_string(finals_.size());
    finals_.push_back(final);
    return staged;
}
void Outputs::publish() {
    std::vector<size_t> archived, installed;
    archived.reserve(finals_.size());
    installed.reserve(finals_.size());
    // Reserve every destination before replacing a WAVE and its sidecar.
    struct Reservations {
        std::vector<fs::path> paths;
        ~Reservations() {
            std::error_code ec;
            for (const auto &path : paths)
                fs::remove(path, ec);
        }
    } reservations;
    reservations.paths.reserve(finals_.size());
    for (const auto &final : finals_) {
        auto lock = final.parent_path() / ".";
        lock += final.filename();
        lock += ".ooa-publish";
        if (!fs::create_directory(lock))
            throw std::runtime_error("output has an active publication: " + utf8_path(lock));
        reservations.paths.push_back(std::move(lock));
    }
    try {
        for (size_t i = 0; i < finals_.size(); ++i) {
            const auto name = std::to_string(i);
            if (overwrite_ && fs::exists(fs::symlink_status(finals_[i]))) {
                if (!fs::is_regular_file(fs::symlink_status(finals_[i])))
                    throw std::runtime_error("output is not a regular file");
                fs::rename(finals_[i], directory_ / ("old-" + name));
                archived.push_back(i);
            }
            // link() publishes the complete file and atomically refuses an existing name.
            fs::create_hard_link(directory_ / name, finals_[i]);
            installed.push_back(i);
        }
    } catch (...) {
        try {
            for (auto i : installed)
                fs::remove(finals_[i]);
            for (auto i : archived)
                fs::rename(directory_ / ("old-" + std::to_string(i)), finals_[i]);
        } catch (const fs::filesystem_error &e) {
            const auto retained = std::move(directory_);
            directory_.clear();
            throw std::runtime_error(std::string(e.what()) + "; previous output retained in " +
                                     utf8_path(retained));
        }
        throw;
    }
}
} // namespace cli

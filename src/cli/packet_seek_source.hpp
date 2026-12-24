// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <vector>

namespace cli {

// Owns the file cursor during both indexing and replay. Keep one mapping
// per physical discontinuity, irrespective of AU and packet boundaries.
class PacketSeekSource {
public:
    struct Extent { std::uint64_t logical, physical; };

    explicit PacketSeekSource(std::ifstream& input) : input_(input) {}

    // Reopen an immutable, validated map. Its extent storage outlives the cursor.
    PacketSeekSource(std::ifstream& input, std::span<const Extent> extents, std::uint64_t size)
        : input_(input), extents_(extents), size_(size) {}

    std::vector<Extent> extents() const {
        std::size_t count{};
        for (const auto& window : windows_) count += window.runs.size();
        std::vector<Extent> result;
        result.reserve(count);
        for (const auto& window : windows_)
            for (const auto& run : window.runs)
                result.push_back({window.logical + run.logical, window.physical + run.physical});
        return result;
    }

    void add(std::uint64_t physical, std::size_t bytes) {
        if (windows_.empty() || physical != next_) {
            if (windows_.empty() || size_ - windows_.back().logical > UINT16_MAX ||
                physical - windows_.back().physical > UINT16_MAX)
                windows_.push_back({size_, physical, {}});
            auto& window = windows_.back();
            window.runs.push_back({static_cast<std::uint16_t>(size_ - window.logical),
                                   static_cast<std::uint16_t>(physical - window.physical)});
        }
        size_ += bytes;
        next_ = physical + bytes;
    }

    void read_at(std::uint64_t offset, std::span<std::uint8_t> destination) {
        if (offset > size_ || destination.size() > size_ - offset)
            throw std::runtime_error("read outside indexed audio stream");
        if (destination.empty()) return;
        if (!extents_.empty()) return read_window(extents_, 0, 0, size_, offset, destination);
        auto window = std::prev(std::ranges::upper_bound(windows_, offset, {}, &Window::logical));
        while (!destination.empty()) {
            const auto next = std::next(window);
            const auto limit = next == windows_.end() ? size_ : next->logical;
            read_window(std::span<const Run>(window->runs), window->logical, window->physical,
                        limit, offset, destination);
            window = next;
        }
    }

private:
    template<class Entry>
    void read_window(std::span<const Entry> runs, std::uint64_t logical, std::uint64_t physical,
                     std::uint64_t limit, std::uint64_t& offset, std::span<std::uint8_t>& destination) {
        auto run = std::prev(std::ranges::upper_bound(runs, offset - logical, {}, &Entry::logical));
        while (run != runs.end() && !destination.empty()) {
            const auto within = offset - logical - run->logical;
            seek(physical + run->physical + within);
            ++run;
            const auto end = run == runs.end() ? limit : logical + run->logical;
            const auto count = static_cast<std::size_t>(
                std::min<std::uint64_t>(end - offset, destination.size()));
            if (!read(destination.first(count)))
                throw std::runtime_error("truncated audio container payload");
            destination = destination.subspan(count);
            offset += count;
        }
    }

    // A long contiguous range can extend past the window. Only the start
    // of each run needs to fit in the two relative offsets.
    struct Run { std::uint16_t logical, physical; };
    struct Window {
        std::uint64_t logical, physical;
        std::vector<Run> runs;
    };
    std::ifstream& input_;
    std::span<const Extent> extents_;
    std::vector<Window> windows_;
    std::uint64_t size_{}, next_{}, cursor_{UINT64_MAX};

    void seek(std::uint64_t position) {
        if (position == cursor_) return;
        // Preserve the file buffer across small gaps between Matroska Blocks.
        if (position > cursor_ && position - cursor_ < 4096)
            input_.ignore(static_cast<std::streamsize>(position - cursor_));
        else input_.seekg(static_cast<std::streamoff>(position));
        if (!input_) throw std::runtime_error("audio container seek failed");
        cursor_ = position;
    }

    bool read(std::span<std::uint8_t> bytes) {
        if (!input_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return false;
        cursor_ += bytes.size();
        return true;
    }
};

} // namespace cli

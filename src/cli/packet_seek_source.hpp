// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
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

    PacketSeekSource(std::ifstream& input, bool matroska) : input_(input), matroska_(matroska) {}

    // Reopen an immutable, validated map. Its extent storage outlives the cursor.
    PacketSeekSource(std::ifstream& input, std::span<const Extent> extents, std::uint64_t size)
        : input_(input), matroska_(false), extents_(extents), size_(size) {}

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

    void add(std::int64_t position, std::span<const std::uint8_t> packet) {
        if (position < 0) throw std::runtime_error("missing audio packet position");
        auto physical = static_cast<std::uint64_t>(position);
        if (matroska_) {
            // All packets of a Block share the position of its TrackNumber.
            if (position != block_) {
                seek(physical);
                skip_header();
                block_ = position;
            } else seek(next_);
            physical = cursor_;
            verify(packet);
        }
        if (windows_.empty() || physical != next_) {
            if (windows_.empty() || size_ - windows_.back().logical > UINT16_MAX ||
                physical - windows_.back().physical > UINT16_MAX)
                windows_.push_back({size_, physical, {}});
            auto& window = windows_.back();
            window.runs.push_back({static_cast<std::uint16_t>(size_ - window.logical),
                                   static_cast<std::uint16_t>(physical - window.physical)});
        }
        size_ += packet.size();
        next_ = physical + packet.size();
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
    bool matroska_;
    std::span<const Extent> extents_;
    std::vector<Window> windows_;
    std::uint64_t size_{}, next_{}, cursor_{UINT64_MAX};
    std::int64_t block_{-1};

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

    // RFC 9559 §10.3. FFmpeg already decoded the lace sizes. Only skip
    // their encoded widths to locate the first byte of the first frame.
    void skip_header() {
        const auto byte = [&] {
            const int value = input_.get();
            if (value < 0) throw std::runtime_error("truncated Matroska Block header");
            ++cursor_;
            return static_cast<std::uint8_t>(value);
        };
        const auto vint = [&] {
            const auto first = byte();
            if (!first) throw std::runtime_error("invalid Matroska Block VINT");
            for (int i = std::countl_zero(first); i; --i) byte();
        };
        vint(); // TrackNumber
        byte();
        byte(); // End of the two-byte timestamp.
        const auto lace = byte() & 6;
        if (!lace) return;
        const auto sizes = byte(); // Frame count minus one. Last size is implicit.
        if (!sizes) throw std::runtime_error("single-frame Matroska lace");
        if (lace == 4) return; // Fixed size.
        for (unsigned i = 0; i < sizes; ++i) {
            if (lace == 6) vint(); // EBML
            else while (byte() == 255) {} // Xiph
        }
    }

    // Matroska ContentEncodings may transform the packet before delivery.
    // A direct file offset is usable only for byte-identical payloads.
    void verify(std::span<const std::uint8_t> packet) {
        std::uint8_t buffer[4096];
        while (!packet.empty()) {
            const auto count = std::min(sizeof buffer, packet.size());
            if (!read({buffer, count}) || std::memcmp(buffer, packet.data(), count))
                throw std::runtime_error("random access requires unmodified Matroska frame bytes");
            packet = packet.subspan(count);
        }
    }
};

} // namespace cli

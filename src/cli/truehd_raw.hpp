// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <optional>
#include <span>
#include <stdexcept>

namespace cli {

// Dolby TrueHD high-level bitstream description §§5.2–5.4. An ordinary
// 272-word AU can start with 0x0110, so the sync at byte 4 takes priority.
class TruehdRawInput {
    static constexpr std::size_t timestamp_bytes = 16;

    static bool has_major_sync(std::span<const std::uint8_t> bytes) {
        return bytes.size() >= 8 && bytes[4] == 0xf8 && bytes[5] == 0x72 &&
               bytes[6] == 0x6f && bytes[7] == 0xba;
    }

    std::optional<std::size_t> prefix_;
    std::array<std::uint8_t, 16384> buffer_;

public:
    // Inspect the first read of a raw file, never a demuxed packet.
    static std::size_t prefix_size(std::span<const std::uint8_t> bytes) {
        return bytes.size() >= 2 && bytes[0] == 1 && bytes[1] == 0x10 && !has_major_sync(bytes)
            ? timestamp_bytes : 0;
    }

    static bool recognizes(std::istream& file) {
        std::array<std::uint8_t, timestamp_bytes + 8> head;
        file.read(reinterpret_cast<char*>(head.data()), head.size());
        const auto bytes = std::span(head).first(static_cast<std::size_t>(file.gcount()));
        const auto offset = prefix_size(bytes);
        return bytes.size() >= offset && has_major_sync(bytes.subspan(offset));
    }

    // Container replay uses the same storage instead of reading a raw file.
    std::span<std::uint8_t> writable() {
        return std::span(buffer_).subspan(prefix_.value_or(0));
    }

    // Preserve the timestamp at the front of the buffer. The decoder and
    // its index see only elementary AU bytes, even on non-seekable input.
    std::span<const std::uint8_t> next(std::istream& file) {
        auto bytes = writable();
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (file.bad()) throw std::runtime_error("FBA read error");
        bytes = bytes.first(static_cast<std::size_t>(file.gcount()));
        if (!prefix_) {
            prefix_ = prefix_size(bytes);
            if (bytes.size() < *prefix_) throw std::runtime_error("TrueHD AU at byte 0: short_timestamp");
            bytes = bytes.subspan(*prefix_);
        }
        return bytes;
    }

    std::span<const std::uint8_t> timestamp() const {
        return std::span(buffer_).first(prefix_.value_or(0));
    }
};

} // namespace cli

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/framer.hpp"
#include <array>
#include <fstream>
#include <stdexcept>
#include <string>

namespace cli {

// The framer may retain the beginning of the next AU. Keep both its
// lookahead and the unconsumed input when moving from preroll to playback.
class DtsRawInput {
  public:
    explicit DtsRawInput(std::ifstream &file) : file_(file) {}

    template<class Next>
    ooa::dts::Framer::Result next(Next read) {
        for (;;) {
            if (bytes_.empty() && !file_.eof()) {
                file_.read(reinterpret_cast<char *>(buffer_.data()), buffer_.size());
                if (file_.bad() || (file_.fail() && !file_.eof())) throw std::runtime_error("DTS input read failed");
                bytes_ = std::span(buffer_).first(static_cast<size_t>(file_.gcount()));
            }
            const auto packet = read(framer_, bytes_);
            if (packet.status == ooa::DtsProbeStatus::error)
                throw std::runtime_error(std::string(packet.error) + " at byte " + std::to_string(packet.byte_offset));
            bytes_ = bytes_.subspan(packet.consumed_bytes);
            if (packet.status != ooa::DtsProbeStatus::need_more) return packet;
        }
    }

    ooa::dts::Framer::Result next() {
        return next([](auto &framer, auto bytes) { return bytes.empty() ? framer.finish() : framer.push(bytes); });
    }

  private:
    std::ifstream &file_;
    ooa::dts::Framer framer_;
    std::array<uint8_t, 32768> buffer_;
    std::span<const uint8_t> bytes_;
};
} // namespace cli

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/framer.hpp"
#include "../dts/hd_file.hpp"
#include <array>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

namespace cli {

// The framer may retain the beginning of the next AU. Keep both its
// lookahead and the unconsumed input when moving from preroll to playback.
class DtsRawInput {
  public:
    explicit DtsRawInput(std::ifstream &file, std::optional<ooa::dts::HdFile> hd = {})
        : file_(file), hd_(std::move(hd)) {
        if (hd_) {
            if (!file_.seekg(static_cast<std::streamoff>(hd_->offset)))
                throw ooa::dts::FileError(hd_->offset, "cannot seek to DTS-HD STRMDATA", ooa::dts::FileError::Kind::io);
            remaining_ = hd_->size;
        }
    }

    template<class Next>
    ooa::dts::Framer::Result next(Next read) {
        for (;;) {
            if (bytes_.empty() && !file_.eof() && (!hd_ || remaining_)) {
                const auto count = hd_ ? std::min<uint64_t>(remaining_, buffer_.size()) : buffer_.size();
                file_.read(reinterpret_cast<char *>(buffer_.data()), static_cast<std::streamsize>(count));
                if (file_.bad() || (file_.fail() && (hd_ || !file_.eof())))
                    throw ooa::dts::FileError({}, "DTS input read failed", ooa::dts::FileError::Kind::io);
                bytes_ = std::span(buffer_).first(static_cast<size_t>(file_.gcount()));
                if (hd_) remaining_ -= bytes_.size();
            }
            auto packet = read(framer_, bytes_);
            if (hd_) packet.byte_offset += hd_->offset;
            if (packet.status == ooa::DtsProbeStatus::error)
                frame_error(packet.byte_offset, packet.error);
            bytes_ = bytes_.subspan(packet.consumed_bytes);
            if (packet.status != ooa::DtsProbeStatus::need_more) return packet;
        }
    }

    ooa::dts::Framer::Result next() {
        auto packet = next([&](auto &framer, auto bytes) {
            return framer.read_exss_chain(bytes, nullptr, hd_ ? &*hd_ : nullptr);
        });
        if (hd_) {
            if (packet.unit.empty() != (units_ == hd_->units))
                frame_error(packet.byte_offset, "DTS-HD AU count disagrees with AUPR-HDR");
            if (!packet.unit.empty()) ++units_;
        }
        return packet;
    }

  private:
    [[noreturn]] static void frame_error(uint64_t offset, std::string_view reason) {
        // Keep the raw framer's diagnostic text and expose its file offset separately.
        ooa::dts::FileError error({}, std::string(reason) + " at byte " + std::to_string(offset),
                                  ooa::dts::framing_kind(reason));
        error.offset = offset;
        throw error;
    }

    std::ifstream &file_;
    std::optional<ooa::dts::HdFile> hd_;
    uint64_t remaining_{};
    unsigned units_{};
    ooa::dts::Framer framer_;
    std::array<uint8_t, 32768> buffer_;
    std::span<const uint8_t> bytes_;
};
} // namespace cli

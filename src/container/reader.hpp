// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "audio_file.hpp"
#include <initializer_list>
#include <istream>
#include <stdexcept>

namespace ooa::container {

class ReadError : public std::runtime_error {
public:
    explicit ReadError(const Result& result)
        : std::runtime_error(result.message + " at byte " + std::to_string(result.error_offset)),
          status(result.status), offset(result.error_offset) {}
    ReadError(Status code, const std::string& message, std::optional<std::uint64_t> pos = {})
        : std::runtime_error(message), status(code), offset(pos) {}

    Status status;
    std::optional<std::uint64_t> offset;
};

// A seekable input and its audio directory. The caller owns the stream.
// Unrecognized inputs are rewound for the elementary stream reader.
class Reader {
public:
    Reader(std::istream& input, std::uint64_t size);
    static bool recognizes(std::istream& input);
    AudioTrack& select(std::optional<std::uint32_t> index, std::initializer_list<Codec> codecs,
                       bool allow_partial = false);
    void packet(const AudioTrack&, const Packet&, std::vector<std::uint8_t>& output, bool append = false);

    std::optional<AudioFile> file;

private:
    std::istream& input_;
};

} // namespace ooa::container

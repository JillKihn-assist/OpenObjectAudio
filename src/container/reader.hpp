// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "audio_file.hpp"
#include <initializer_list>
#include <istream>

namespace ooa::container {

// A seekable input and its audio directory. The caller owns the stream.
// Unrecognized inputs are rewound for the elementary stream reader.
class Reader {
public:
    Reader(std::istream& input, std::uint64_t size);
    static bool recognizes(std::istream& input);
    AudioTrack& select(std::optional<std::uint32_t> index, std::initializer_list<Codec> codecs);
    void packet(const AudioTrack&, const Packet&, std::vector<std::uint8_t>& output, bool append = false);

    std::optional<AudioFile> file;

private:
    std::istream& input_;
};

} // namespace ooa::container

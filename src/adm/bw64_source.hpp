// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "source.hpp"

#include <cstddef>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace bw64 { class Bw64Reader; }

namespace ooa::adm_detail {

struct Bw64Limits {
    // Metadata limits apply to encoded AXML bytes, CHNA capacity (including
    // unused rows), ds64 size-table entries, and the top-level chunk index.
    std::size_t max_axml_bytes = 16 * 1024 * 1024;
    std::uint32_t max_chna_slots = 65536;
    std::uint32_t max_ds64_entries = 4096;
    std::size_t max_chunks = 65536;
    // Encoded PCM scratch in one operation. Larger requests may return partial reads.
    std::size_t max_pcm_bytes = 256 * 1024;
};

enum class Bw64ErrorKind { corrupt, unsupported, resource_limit, io, invalid_argument };

struct Bw64Error : std::runtime_error {
    Bw64Error(Bw64ErrorKind kind, std::optional<std::uint64_t> offset,
              const std::string& message);
    Bw64ErrorKind kind;
    std::optional<std::uint64_t> offset;
};

// Owns a single seekable input. Use from one worker, with positions relative
// to the beginning of the stream and the first PCM frame, respectively.
class Bw64Source {
public:
    explicit Bw64Source(std::unique_ptr<std::istream> stream, const Bw64Limits& limits = {});
    explicit Bw64Source(const std::filesystem::path& path, const Bw64Limits& limits = {});
    ~Bw64Source() noexcept;

    const PcmFormat& format() const noexcept { return format_; }

    // Views borrow this source. An empty AXML payload is distinct from an
    // absent chunk. take_axml() transfers its bytes once and invalidates views.
    std::optional<std::string_view> axml() const noexcept;
    std::optional<std::string> take_axml() noexcept;
    bool has_chna() const noexcept { return has_chna_; }
    std::span<const ChnaEntry> chna() const noexcept { return chna_; }

    // Presence alone says nothing about the contents of these XML chunks.
    bool has_bxml() const noexcept { return has_bxml_; }
    bool has_sxml() const noexcept { return has_sxml_; }

    std::uint64_t position() const noexcept;
    // Seeking to frame_count is allowed. On I/O failure the cursor is unchanged
    // and the caller may recover with a subsequent successful seek.
    void seek(std::uint64_t frame);
    // Interleaved normalized float PCM. Requires space for at least one frame
    // and returns the number of complete frames written, with zero at EOF.
    std::size_t read(std::span<float> interleaved);

private:
    std::unique_ptr<std::istream> stream_;
    std::unique_ptr<bw64::Bw64Reader> reader_;
    PcmFormat format_;
    std::optional<std::string> axml_;
    std::vector<ChnaEntry> chna_;
    bool has_chna_{};
    bool has_bxml_{};
    bool has_sxml_{};
};

} // namespace ooa::adm_detail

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
#include <utility>
#include <vector>

namespace bw64 { class Bw64Reader; }

namespace ooa::adm_detail {

struct Bw64Limits {
    // Per document, both encoded and decoded, including BXML and SXML.
    std::size_t max_axml_bytes = 16 * 1024 * 1024;
    std::uint32_t max_chna_slots = 65536; // Includes unused rows.
    std::uint32_t max_ds64_entries = 4096;
    // Each of the top-level, SXML sub-chunk and alignment point tables.
    std::size_t max_chunks = 65536;
    // Encoded PCM scratch in one operation. Larger requests may return partial reads.
    std::size_t max_pcm_bytes = 256 * 1024;
};

struct SxmlEntry {
    std::uint64_t offset; // Absolute position of the first encoded XML byte.
    std::uint32_t bytes;
    std::uint32_t samples; // Per channel.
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
    std::vector<ChnaEntry> take_chna() noexcept { return std::move(chna_); }
    // Share the top-level container tables' limits across synchronised files.
    Bw64Limits remaining_container_limits() const;

    // Alternative carriers are opened explicitly. Indexing skips the XML
    // payloads. Pass read_xml an entry from this source's index.
    bool has_bxml() const noexcept { return has_bxml_; }
    bool has_sxml() const noexcept { return has_sxml_; }
    std::string read_bxml();
    std::vector<SxmlEntry> index_sxml();
    std::string read_xml(const SxmlEntry& entry);
    // Available after a successful read_bxml() or index_sxml(), respectively.
    bool bxml_compressed() const noexcept { return bxml_format_ == 1; }
    bool sxml_compressed() const noexcept { return sxml_format_ == 1; }

    std::uint64_t position() const noexcept;
    bool needs_seek() const noexcept;
    std::size_t read_capacity() const noexcept;
    // Seeking to frame_count is allowed. On I/O failure the cursor is unchanged
    // and the caller may recover with a subsequent successful seek.
    void seek(std::uint64_t frame);
    // Interleaved normalized float PCM. Requires space for at least one frame
    // and returns the number of complete frames written, with zero at EOF.
    std::size_t read(std::span<float> interleaved);

private:
    std::unique_ptr<std::istream> stream_;
    std::unique_ptr<bw64::Bw64Reader> reader_;
    Bw64Limits limits_;
    PcmFormat format_;
    std::optional<std::string> axml_;
    std::vector<ChnaEntry> chna_;
    bool has_chna_{};
    bool has_bxml_{};
    bool has_sxml_{};
    std::uint16_t bxml_format_{};
    std::uint16_t sxml_format_{};
};

} // namespace ooa::adm_detail

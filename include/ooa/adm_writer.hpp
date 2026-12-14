// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/cpp_export.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace ooa {

// Writes BW64 files with CHNA and AXML for one explicit subset of ADM:
// polar point objects and DirectSpeakers beds from the ITU-R BS.2094 common
// definitions, presented by one or more programmes, as integer PCM. The
// result is read back by AdmReader with the same track identities, PCM,
// programmes and timeline. All names are nonempty UTF-8 strings containing
// only XML 1.0 characters.

enum class AdmWriterErrorKind { invalid_argument, invalid_state, io };

class OOA_CPP_PUBLIC AdmWriterError final : public std::runtime_error {
public:
    AdmWriterError(AdmWriterErrorKind kind, const std::string& message);
    ~AdmWriterError() noexcept override;
    [[nodiscard]] AdmWriterErrorKind kind() const noexcept { return kind_; }

private:
    AdmWriterErrorKind kind_;
};

// Integer PCM word size. Samples are scaled by 2^(bits-1), rounded to the
// nearest integer and clipped to the word, as libbw64 writes them.
enum class AdmWriterSampleFormat { int16, int24, int32 };

// One audioBlockFormat of an Objects channel. Times are in samples on the
// programme timeline and written as exact fractional ADM time; a block ends
// before 100 hours, the limit of ADM clock times. libadm writes the position
// as single-precision values with six decimals, and the gain with six
// decimals as a linear value or in dB, whichever reads back nearer.
struct AdmWriterPolarBlock {
    std::uint64_t start{};
    std::uint64_t duration{}; // Positive.
    double azimuth{};          // Degrees, -180 to 180, left positive.
    double elevation{};        // Degrees, -90 to 90, up positive.
    double distance{1.0};      // 0 to 1.
    double gain{1.0};          // Linear, finite and non-negative.
    // Absent: the position moves from the preceding block's over the whole
    // block. Present: jumpPosition, moving over this many samples (0 jumps at
    // the block start). libadm writes interpolationLength in seconds with five
    // decimals, so the length is a whole number of 10-microsecond steps.
    std::optional<std::uint64_t> jump_interpolation;
};

// One mono Objects channel on one physical track.
struct AdmWriterObject {
    std::string name;
    // In time order, non-overlapping; gaps are allowed. Not empty. Outside
    // its blocks the object is inactive and readers do not present its track.
    std::vector<AdmWriterPolarBlock> blocks;
};

// A DirectSpeakers bed referencing the common definitions pack for a
// BS.2051 layout: "0+1+0", "0+2+0", "0+5+0", "2+5+0", "4+5+0", "4+5+1",
// "3+7+0", "4+9+0", "9+10+3", "0+7+0" or "4+7+0". One physical track per
// loudspeaker in the common definitions' order.
struct AdmWriterBed {
    std::string name;
    std::string layout;
};

using AdmWriterItem = std::variant<AdmWriterObject, AdmWriterBed>;

struct AdmWriterProgramme {
    std::string name;
    // Indices into AdmWriterDescription::items, each at most once. Each
    // item becomes one audioContent holding its audioObject.
    std::vector<std::size_t> items;
};

struct AdmWriterDescription {
    std::uint32_t sample_rate{48000};
    AdmWriterSampleFormat sample_format{AdmWriterSampleFormat::int24};
    // Physical tracks follow the items in this order.
    std::vector<AdmWriterItem> items;
    // At least one. Each programme starts at sample 0 and ends at the
    // number of frames written, which finish() records in the AXML.
    std::vector<AdmWriterProgramme> programmes;
};

// One CHNA row as written. Rows follow the physical tracks.
struct AdmWrittenTrack {
    std::uint32_t physical_track{}; // One-based.
    std::size_t item{};             // Index into AdmWriterDescription::items.
    std::string uid;                // ATU_xxxxxxxx
    std::string track_format_id;    // AT_xxxxxxxx_xx
    std::string pack_format_id;     // AP_xxxxxxxx
    std::string channel_format_id;  // AC_xxxxxxxx
    std::optional<std::string> speaker_label; // Bed tracks: the common definitions label.
};

struct AdmWriteResult {
    std::uint64_t frames{};
    std::vector<std::string> programme_ids; // In AdmWriterDescription order.
    std::vector<std::string> object_ids;    // One per item, in item order.
    std::vector<AdmWrittenTrack> tracks;
    std::string axml; // Exactly as stored in the file.
};

// Experimental matching-compiler/stdlib interface. Serialize calls on one
// worker. The file appears at its path only when finish() succeeds: until
// then the writer fills a temporary file in the host-controlled output
// directory. An unfinished writer removes its own temporary file. A different
// file placed at that path is left untouched and finish() reports io.
class AdmWriter final {
public:
    // Validates the description and opens the temporary file. The output
    // path must be nonempty and free of embedded NULs. Relative paths are
    // resolved against the current directory at creation.
    [[nodiscard]] static OOA_CPP_PUBLIC std::unique_ptr<AdmWriter> create(
        const std::filesystem::path& path, AdmWriterDescription description);
    OOA_CPP_PUBLIC ~AdmWriter() noexcept;
    AdmWriter(const AdmWriter&) = delete;
    AdmWriter& operator=(const AdmWriter&) = delete;

    [[nodiscard]] OOA_CPP_PUBLIC std::uint32_t channels() const noexcept;
    [[nodiscard]] OOA_CPP_PUBLIC std::uint64_t frames_written() const noexcept;
    // planes[track] points to frames samples for each physical track in
    // order. Non-finite samples, and frames that would take the programme to
    // 100 hours, are an invalid_argument error before anything is written;
    // samples outside -1 to 1 are clipped.
    OOA_CPP_PUBLIC void write(const float* const* planes, std::uint32_t frames);
    // Writes the AXML after the PCM, closes the file and moves it to its
    // path, replacing any file there. A block ending after the frames written
    // is an invalid_state error that leaves the writer open for more frames.
    // An I/O failure, which may come from an earlier write, leaves the
    // destination unchanged. The writer can then only be destroyed.
    OOA_CPP_PUBLIC AdmWriteResult finish();

private:
    struct Impl;
    explicit AdmWriter(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace ooa

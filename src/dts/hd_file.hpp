// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_access_unit.hpp>

#include <algorithm>
#include <array>
#include <compare>
#include <cstdint>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ooa::dts {

struct FileError : std::runtime_error {
    enum class Kind { corrupt, truncated, unsupported, io, backend, allocation, invalid_argument };

    FileError(std::optional<std::uint64_t> pos, std::string_view reason, Kind code = Kind::corrupt)
        : std::runtime_error((pos ? "byte " + std::to_string(*pos) + ": " : "") + std::string(reason)),
          offset(pos), kind(code) {}

    FileError(const FileError& error, const char* prefix)
        : std::runtime_error(std::string(prefix) + error.what()), offset(error.offset), kind(error.kind) {}

    std::optional<std::uint64_t> offset;
    Kind kind;
};

inline FileError::Kind framing_kind(std::string_view error) {
    using Kind = FileError::Kind;
    if (error.starts_with("truncated_")) return Kind::truncated;
    if (error.starts_with("unsupported_")) return Kind::unsupported;
    return Kind::corrupt;
}

struct HdFilePresentation {
    unsigned rate{}, samples_per_unit{};
    std::uint64_t samples{}; // Original presentation length at rate, after delay.
    unsigned delay{};
    std::optional<std::string> name; // AUPRINFO text, Table E.13.
};

// One Branch_Point_Frame_Index of Table E.20. Frames count the STRMDATA AUs
// from zero, including the frames an authoring tool skips for codec delay.
struct HdBranchPoint {
    unsigned frame{}, entry{}; // Position in the table; equal frames stay separate.
    auto operator<=>(const HdBranchPoint&) const = default;
};

struct HdFile {
    std::uint64_t offset{}, size{}; // STRMDATA payload in the file.
    unsigned units{}, count{};
    std::array<HdFilePresentation, 8> presentations{}; // Indexed by Audio_Pres_Index.
    bool branch_table{}; // BRANCHPT present, possibly empty.
};

// ATSC A/103:2014 Annex E. Only DTSHDHDR has a fixed position. Skip audio
// and unrelated chunks when gathering timing for the shared AU sequence.
// Marker queries and branch playback retain the optional index separately.
// Subsequent AU probes only need the directory.
inline std::optional<HdFile> read_hd_file(std::ifstream& file, std::vector<HdBranchPoint>* points = nullptr) {
    using Kind = FileError::Kind;
    const auto seek = [&](std::uint64_t offset) {
        if (!file.seekg(static_cast<std::streamoff>(offset))) throw FileError(offset, "DTS-HD seek failed", Kind::io);
    };
    std::array<char, 21> bytes;
    file.read(bytes.data(), 8);
    if (!file || std::string_view(bytes.data(), 8) != "DTSHDHDR") {
        if (file.bad()) throw FileError(0, "DTS-HD input read failed", Kind::io);
        file.clear();
        seek(0);
        return std::nullopt;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff end = file.tellg();
    if (end < 0) throw FileError(0, "cannot determine DTS-HD file size", Kind::io);
    const auto length = static_cast<std::uint64_t>(end);
    seek(0);

    const auto read = [&](std::uint64_t offset, unsigned count) {
        if (!file.read(bytes.data(), count))
            throw FileError(offset + static_cast<std::uint64_t>(file.gcount()), "DTS-HD read failed", Kind::io);
    };
    const auto number = [&](unsigned at, unsigned count) {
        std::uint64_t value{};
        for (unsigned i = 0; i < count; ++i)
            value = (value << 8) | static_cast<unsigned char>(bytes[at + i]);
        return value;
    };

    HdFile result;
    std::uint64_t branch_offset{};
    unsigned branch_width{}, branch_entries{};
    for (std::uint64_t pos = 0; pos < length;) {
        const auto available = length - pos;
        if (available < 16) throw FileError(length, "truncated DTS-HD chunk header", Kind::truncated);
        read(pos, 16);
        const std::string_view id(bytes.data(), 8);
        const auto size = number(8, 8);
        const auto payload = pos + 16;
        if (size > length - payload) throw FileError(pos + 8, "DTS-HD chunk exceeds file size", Kind::truncated);
        if (size % 4) throw FileError(pos + 8, "unaligned DTS-HD chunk size");

        if (id == "DTSHDHDR") {
            if (pos) throw FileError(pos, "duplicate DTSHDHDR");
            if (size < 14) throw FileError(pos + 8, "short DTSHDHDR");
            read(payload, 14);
            if (number(0, 4)) throw FileError(payload, "unsupported DTSHDHDR version", Kind::unsupported);
            result.count = static_cast<unsigned>(number(12, 1));
            if (!result.count || result.count > result.presentations.size())
                throw FileError(payload + 12, "expected one to eight DTS-HD audio presentations");
        } else if (id == "AUPR-HDR") {
            if (size < 21) throw FileError(pos + 8, "short AUPR-HDR");
            read(payload, 21);
            const auto index = static_cast<unsigned>(number(0, 1));
            if (index >= result.count) throw FileError(payload, "AUPR-HDR presentation index out of range");
            auto& timing = result.presentations[index];
            if (timing.rate) throw FileError(payload, "duplicate AUPR-HDR presentation index");
            // Table E.11 adds backward-compatible Core metadata and LSB trim conditionally.
            const auto flags = number(1, 2);
            const auto required = 21u + ((flags & 3) == 3 ? 7u : 0u) + ((flags & 4) ? 1u : 0u);
            if (size < required) throw FileError(pos + 8, "short AUPR-HDR metadata");
            timing.rate = static_cast<unsigned>(number(3, 3));
            const auto units = static_cast<unsigned>(number(6, 4));
            timing.samples_per_unit = static_cast<unsigned>(number(10, 2));
            timing.samples = number(12, 5);
            timing.delay = static_cast<unsigned>(number(19, 2));
            if (!timing.rate) throw FileError(payload + 3, "zero AUPR-HDR sample rate");
            if (!units) throw FileError(payload + 6, "zero AUPR-HDR frame count");
            if (result.units && units != result.units) throw FileError(payload + 6, "inconsistent AUPR-HDR frame counts");
            result.units = units;
            if (!timing.samples_per_unit) throw FileError(payload + 10, "zero AUPR-HDR frame duration");
            const auto total = std::uint64_t{units} * timing.samples_per_unit;
            if (!timing.samples || timing.samples > total) throw FileError(payload + 12, "invalid AUPR-HDR length");
            if (timing.delay + timing.samples > total) throw FileError(payload + 19, "invalid AUPR-HDR delay");
        } else if (id == "AUPRINFO") {
            // Table E.13: an index, then ASCII text ended by NUL or alignment.
            if (!size) throw FileError(pos + 8, "short AUPRINFO");
            read(payload, 1);
            const auto index = static_cast<unsigned>(number(0, 1));
            if (index >= result.count) throw FileError(payload, "AUPRINFO presentation index out of range");
            auto& name = result.presentations[index].name;
            if (name) throw FileError(payload, "duplicate AUPRINFO presentation index");
            // Reserved data after the text can span the rest of the chunk.
            auto& text = name.emplace();
            for (std::uint64_t i = 1; i < size; ++i) {
                const auto c = file.get();
                if (c == std::char_traits<char>::eof()) throw FileError(payload + i, "DTS-HD read failed", Kind::io);
                if (!c) break;
                if (c > 0x7f) throw FileError(payload + i, "non-ASCII AUPRINFO text");
                if (text.size() == 65536) throw FileError(payload + i, "AUPRINFO text exceeds 64 KiB", Kind::unsupported);
                text.push_back(static_cast<char>(c));
            }
        } else if (id == "BRANCHPT") {
            // Table E.20 gives 4 bytes for the count. OOA accepts widths up to 8 bytes.
            if (result.branch_table) throw FileError(pos, "duplicate BRANCHPT");
            if (size < 5) throw FileError(pos + 8, "short BRANCHPT");
            read(payload, 5);
            branch_entries = static_cast<unsigned>(number(0, 4));
            branch_width = static_cast<unsigned>(number(4, 1));
            if (!branch_width || branch_width > 8) throw FileError(payload + 4, "unsupported BRANCHPT entry size", Kind::unsupported);
            if (branch_entries > (size - 5) / branch_width) throw FileError(payload, "BRANCHPT table exceeds chunk size");
            // Use the same entry budget as the DTS MP4 sample index.
            if (points && branch_entries > (1u << 24)) throw FileError(payload, "too many BRANCHPT entries to index", Kind::unsupported);
            result.branch_table = true;
            branch_offset = payload + 5;
        } else if (id == "STRMDATA") {
            if (result.size) throw FileError(pos, "duplicate STRMDATA");
            if (!size) throw FileError(pos + 8, "empty STRMDATA");
            result.offset = payload;
            result.size = size;
        }
        pos = payload + size;
        if (pos < length) seek(pos);
    }
    for (const auto& timing : std::span(result.presentations).first(result.count))
        if (!timing.rate) throw FileError(length, "missing AUPR-HDR");
    if (!result.size) throw FileError(length, "missing STRMDATA");
    // Frame counts come from AUPR-HDR, which may follow the table.
    if (points) {
        points->clear();
        points->reserve(branch_entries);
    }
    if (branch_entries) seek(branch_offset);
    for (unsigned k = 0; k < branch_entries; ++k) {
        const auto offset = branch_offset + std::uint64_t{k} * branch_width;
        read(offset, branch_width);
        const auto frame = number(0, branch_width);
        if (frame >= result.units) throw FileError(offset, "BRANCHPT frame index past last frame");
        if (points) points->push_back({static_cast<unsigned>(frame), k});
    }
    seek(result.offset);
    return result;
}

enum class HdMarkerPlacement { leading_trim, audio, end, trailing_trim };

// A branch point on one presentation's clock. Each frame lasts
// Samples_Per_Frame_At_Max_Fs; the sample counts from the first original
// sample after Codec_Delay_At_Max_Fs (Table E.11), like --ranges.
struct HdMarker {
    HdBranchPoint point;
    std::int64_t sample{};
    HdMarkerPlacement placement{};
};

inline HdMarker hd_file_marker(const HdFilePresentation& timing, const HdBranchPoint& point) {
    // frame < units < 2^32 and spu < 2^16, so the product fits.
    const auto start = std::int64_t{point.frame} * timing.samples_per_unit;
    const auto sample = start - static_cast<std::int64_t>(timing.delay);
    const auto length = static_cast<std::int64_t>(timing.samples);
    const auto placement = sample < 0 ? HdMarkerPlacement::leading_trim
        : sample < length             ? HdMarkerPlacement::audio
        : sample == length            ? HdMarkerPlacement::end
                                      : HdMarkerPlacement::trailing_trim;
    return {point, sample, placement};
}

// Presentations whose AUPRINFO text equals name, in index order.
inline std::vector<unsigned> hd_file_presentations_named(const HdFile& file, std::string_view name) {
    std::vector<unsigned> found;
    for (unsigned p = 0; p < file.count; ++p)
        if (file.presentations[p].name == name) found.push_back(p);
    return found;
}

// ATSC Table E.11 uses each presentation's maximum sampling frequency.
// TS 102 114 §7.5.2 gives the shared duration and the active logical IDs.
inline std::string_view hd_file_unit_error(const HdFile& file, const DtsAccessUnitResult& au) {
    const auto& hd = au.hd;
    if (file.count != (au.has_hd() ? hd.presentation_count : 1u))
        return "DTS-HD presentation count disagrees with DTSHDHDR";
    // A stateless ExSS probe can omit the sole presentation's clock.
    // Restored declarations have static_fields set and are checked below.
    if (au.has_hd() && !hd.static_fields) return {};
    const auto& core = au.core;
    const auto core_rate = core.sample_rate * (core.extension_present && core.extension_id == 2 ? 2u : 1u);
    const auto ticks = au.has_hd() ? hd.duration_samples : core.samples + core.padding_samples();
    const auto clock = au.has_hd() ? hd.reference_clock : core.sample_rate;
    const bool external = hd.has_external_primary();
    for (unsigned p = 0; p < file.count; ++p) {
        const auto& timing = file.presentations[p];
        auto hz = core_rate;
        if (au.has_hd()) {
            // The AU inspector folds all active ExSS layers into one mask.
            // A separate primary Core occupies logical asset zero (§7.5.3.2).
            const auto mask = hd.presentations[p].asset_masks[0];
            const bool uses_primary = external && (mask & 1u);
            if (uses_primary && !au.has_core()) return "unknown DTS-HD external primary sample rate";
            hz = uses_primary ? core_rate : 0;
            for (const auto& asset : std::span(hd.assets).first(hd.asset_count))
                if (mask & (1u << asset.index)) hz = std::max(hz, asset.sample_rate);
        }
        if (hz != timing.rate) return "DTS-HD sample rate disagrees with AUPR-HDR";
        if (std::uint64_t{ticks} * timing.rate != std::uint64_t{clock} * timing.samples_per_unit)
            return "DTS-HD frame duration disagrees with AUPR-HDR";
    }
    return {};
}

// Table E.16. Call with the last AU through the end of STRMDATA. Count
// padding from the declared end of a physical frame, since coded data can
// itself end in zeros. The AU parser still validates the substream chain.
inline std::span<const std::uint8_t> hd_file_payload(std::span<const std::uint8_t> last_au) noexcept {
    std::size_t pos = 0;
    while (pos < last_au.size()) {
        const auto frame = probe_dts_frame(last_au.subspan(pos), true);
        if (!frame.consumed_bytes) break;
        pos += frame.consumed_bytes;
        const auto tail = last_au.subspan(pos);
        if (tail.size() < 4) {
            if (std::ranges::all_of(tail, [](auto byte) { return byte == 0; })) return last_au.first(pos);
            break;
        }
        // Packed or DWORD-aligned substreams within the AU.
        if (tail.front() == 0) pos += (4 - pos % 4) % 4;
    }
    return last_au;
}

} // namespace ooa::dts

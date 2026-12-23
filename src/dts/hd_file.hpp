// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_access_unit.hpp>

#include <algorithm>
#include <array>
#include <limits>
#include <cstdint>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ooa::dts {

struct HdFilePresentation {
    unsigned rate{}, samples_per_unit{};
    std::uint64_t samples{}; // Original presentation length at rate, after delay.
    unsigned delay{};
    std::optional<std::string> name; // AUPRINFO text, Table E.13.
};

// One Branch_Point_Frame_Index of Table E.20. Frames count the STRMDATA AUs
// from zero, including the frames an authoring tool skips for codec delay.
struct HdBranchPoint {
    std::uint64_t frame{};
    unsigned entry{}; // Position in the table; equal frames stay separate.
};

struct HdFile {
    std::uint64_t offset{}, size{}; // STRMDATA payload in the file.
    unsigned units{}, count{};
    std::array<HdFilePresentation, 8> presentations{}; // Indexed by Audio_Pres_Index.
    bool branch_table{};                     // BRANCHPT present, possibly empty.
    std::vector<HdBranchPoint> branch_points; // Table order.
};

// ATSC A/103:2014 Annex E. Only DTSHDHDR has a fixed position. Skip audio
// and unrelated chunks when gathering timing for the shared AU sequence.
inline std::optional<HdFile> read_hd_file(std::ifstream& file) {
    const auto error = [](std::uint64_t offset, const char* reason) {
        return std::runtime_error("byte " + std::to_string(offset) + ": " + reason);
    };
    const auto seek = [&](std::uint64_t offset) {
        if (!file.seekg(static_cast<std::streamoff>(offset))) throw error(offset, "DTS-HD seek failed");
    };
    std::array<char, 21> bytes;
    file.read(bytes.data(), 8);
    if (!file || std::string_view(bytes.data(), 8) != "DTSHDHDR") {
        if (file.bad()) throw error(0, "DTS-HD input read failed");
        file.clear();
        seek(0);
        return std::nullopt;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff end = file.tellg();
    if (end < 0) throw error(0, "cannot determine DTS-HD file size");
    const auto length = static_cast<std::uint64_t>(end);
    seek(0);

    const auto read = [&](std::uint64_t offset, unsigned count) {
        if (!file.read(bytes.data(), count))
            throw error(offset + static_cast<std::uint64_t>(file.gcount()), "DTS-HD read failed");
    };
    const auto number = [&](unsigned at, unsigned count) {
        std::uint64_t value{};
        for (unsigned i = 0; i < count; ++i)
            value = (value << 8) | static_cast<unsigned char>(bytes[at + i]);
        return value;
    };

    const auto read_text = [&](std::uint64_t offset, std::uint64_t count) {
        std::string text(static_cast<std::size_t>(count), '\0');
        if (count && !file.read(text.data(), static_cast<std::streamsize>(count)))
            throw error(offset + static_cast<std::uint64_t>(file.gcount()), "DTS-HD read failed");
        return text;
    };

    HdFile result;
    std::uint64_t branch_offset{};
    unsigned branch_width{};
    for (std::uint64_t pos = 0; pos < length;) {
        const auto available = length - pos;
        if (available < 16) throw error(length, "truncated DTS-HD chunk header");
        read(pos, 16);
        const std::string_view id(bytes.data(), 8);
        const auto size = number(8, 8);
        const auto payload = pos + 16;
        if (size > length - payload) throw error(pos + 8, "DTS-HD chunk exceeds file size");
        if (size % 4) throw error(pos + 8, "unaligned DTS-HD chunk size");

        if (id == "DTSHDHDR") {
            if (pos) throw error(pos, "duplicate DTSHDHDR");
            if (size < 14) throw error(pos + 8, "short DTSHDHDR");
            read(payload, 14);
            if (number(0, 4)) throw error(payload, "unsupported DTSHDHDR version");
            result.count = static_cast<unsigned>(number(12, 1));
            if (!result.count || result.count > result.presentations.size())
                throw error(payload + 12, "expected one to eight DTS-HD audio presentations");
        } else if (id == "AUPR-HDR") {
            if (size < 21) throw error(pos + 8, "short AUPR-HDR");
            read(payload, 21);
            const auto index = static_cast<unsigned>(number(0, 1));
            if (index >= result.count) throw error(payload, "AUPR-HDR presentation index out of range");
            auto& timing = result.presentations[index];
            if (timing.rate) throw error(payload, "duplicate AUPR-HDR presentation index");
            // Table E.11 adds backward-compatible Core metadata and LSB trim conditionally.
            const auto flags = number(1, 2);
            const auto required = 21u + ((flags & 3) == 3 ? 7u : 0u) + ((flags & 4) ? 1u : 0u);
            if (size < required) throw error(pos + 8, "short AUPR-HDR metadata");
            timing.rate = static_cast<unsigned>(number(3, 3));
            const auto units = static_cast<unsigned>(number(6, 4));
            timing.samples_per_unit = static_cast<unsigned>(number(10, 2));
            timing.samples = number(12, 5);
            timing.delay = static_cast<unsigned>(number(19, 2));
            if (!timing.rate) throw error(payload + 3, "zero AUPR-HDR sample rate");
            if (!units) throw error(payload + 6, "zero AUPR-HDR frame count");
            if (result.units && units != result.units) throw error(payload + 6, "inconsistent AUPR-HDR frame counts");
            result.units = units;
            if (!timing.samples_per_unit) throw error(payload + 10, "zero AUPR-HDR frame duration");
            const auto total = std::uint64_t{units} * timing.samples_per_unit;
            if (!timing.samples || timing.samples > total) throw error(payload + 12, "invalid AUPR-HDR length");
            if (timing.delay + timing.samples > total) throw error(payload + 19, "invalid AUPR-HDR delay");
        } else if (id == "AUPRINFO") {
            // Table E.13: an index, then ASCII text ended by NUL or alignment.
            if (!size) throw error(pos + 8, "short AUPRINFO");
            const auto data = read_text(payload, size);
            const auto index = static_cast<unsigned char>(data[0]);
            if (index >= result.count) throw error(payload, "AUPRINFO presentation index out of range");
            auto& name = result.presentations[index].name;
            if (name) throw error(payload, "duplicate AUPRINFO presentation index");
            const auto text = std::string_view(data).substr(1);
            const auto end = std::min(text.find('\0'), text.size());
            for (std::size_t i = 0; i < end; ++i)
                if (static_cast<unsigned char>(text[i]) > 0x7f) throw error(payload + 1 + i, "non-ASCII AUPRINFO text");
            name.emplace(text.substr(0, end));
        } else if (id == "BRANCHPT") {
            // Table E.20 lists a 4-byte entry count and entries of 1 to 8 bytes.
            if (result.branch_table) throw error(pos, "duplicate BRANCHPT");
            if (size < 5) throw error(pos + 8, "short BRANCHPT");
            read(payload, 5);
            const auto entries = number(0, 4);
            const auto width = static_cast<unsigned>(number(4, 1));
            if (!width || width > 8) throw error(payload + 4, "unsupported BRANCHPT entry size");
            if (entries > (size - 5) / width) throw error(payload, "BRANCHPT table exceeds chunk size");
            const auto table = read_text(payload + 5, entries * width);
            result.branch_table = true;
            result.branch_points.reserve(static_cast<std::size_t>(entries));
            for (std::uint64_t k = 0; k < entries; ++k) {
                std::uint64_t frame{};
                for (unsigned i = 0; i < width; ++i)
                    frame = (frame << 8) | static_cast<unsigned char>(table[static_cast<std::size_t>(k * width + i)]);
                result.branch_points.push_back({frame, static_cast<unsigned>(k)});
            }
            branch_offset = payload + 5;
            branch_width = width;
        } else if (id == "STRMDATA") {
            if (result.size) throw error(pos, "duplicate STRMDATA");
            if (!size) throw error(pos + 8, "empty STRMDATA");
            result.offset = payload;
            result.size = size;
        }
        pos = payload + size;
        if (pos < length) seek(pos);
    }
    for (const auto& timing : std::span(result.presentations).first(result.count))
        if (!timing.rate) throw error(length, "missing AUPR-HDR");
    if (!result.size) throw error(length, "missing STRMDATA");
    // Frame counts come from AUPR-HDR, which may follow the table.
    for (const auto& point : result.branch_points)
        if (point.frame >= result.units)
            throw error(branch_offset + std::uint64_t{point.entry} * branch_width, "BRANCHPT frame index past last frame");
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

inline HdMarker hd_file_marker(const HdFile& file, unsigned presentation, const HdBranchPoint& point) {
    const auto& timing = file.presentations.at(presentation);
    // frame < units < 2^32 and spu < 2^16, so the product fits.
    const auto start = static_cast<std::int64_t>(point.frame * timing.samples_per_unit);
    const auto sample = start - static_cast<std::int64_t>(timing.delay);
    const auto length = static_cast<std::int64_t>(timing.samples);
    const auto placement = sample < 0 ? HdMarkerPlacement::leading_trim
        : sample < length             ? HdMarkerPlacement::audio
        : sample == length            ? HdMarkerPlacement::end
                                      : HdMarkerPlacement::trailing_trim;
    return {point, sample, placement};
}

// Markers of one presentation with begin <= sample < end, by sample then
// table position. Repeated frames are returned once per table entry.
inline std::vector<HdMarker> hd_file_markers(const HdFile& file, unsigned presentation,
                                             std::int64_t begin = std::numeric_limits<std::int64_t>::min(),
                                             std::int64_t end = std::numeric_limits<std::int64_t>::max()) {
    if (presentation >= file.count) throw std::out_of_range("DTS-HD presentation outside the file directory");
    std::vector<HdMarker> markers;
    for (const auto& point : file.branch_points) {
        const auto marker = hd_file_marker(file, presentation, point);
        if (marker.sample >= begin && marker.sample < end) markers.push_back(marker);
    }
    std::ranges::stable_sort(markers, {}, &HdMarker::sample);
    return markers;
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

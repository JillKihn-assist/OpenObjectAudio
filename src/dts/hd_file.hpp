// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_access_unit.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace ooa::dts {

struct HdFile {
    std::uint64_t offset{}, size{}; // STRMDATA payload in the file.
    unsigned rate{}, units{}, samples_per_unit{};
    std::uint64_t samples{}; // Original presentation length at rate, after delay.
    unsigned delay{};
};

// ATSC A/103:2014 Annex E. Only DTSHDHDR has a fixed position. Skip audio
// and unrelated chunks when looking for the single presentation's timing.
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

    HdFile result;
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
            if (number(12, 1) != 1) throw error(payload + 12, "expected one DTS-HD audio presentation");
        } else if (id == "AUPR-HDR") {
            if (result.units) throw error(pos, "multiple DTS-HD audio presentations");
            if (size < 21) throw error(pos + 8, "short AUPR-HDR");
            read(payload, 21);
            if (number(0, 1)) throw error(payload, "expected DTS-HD presentation index zero");
            // Table E.11 adds backward-compatible Core metadata and LSB trim conditionally.
            const auto flags = number(1, 2);
            const auto required = 21u + ((flags & 3) == 3 ? 7u : 0u) + ((flags & 4) ? 1u : 0u);
            if (size < required) throw error(pos + 8, "short AUPR-HDR metadata");
            result.rate = static_cast<unsigned>(number(3, 3));
            result.units = static_cast<unsigned>(number(6, 4));
            result.samples_per_unit = static_cast<unsigned>(number(10, 2));
            result.samples = number(12, 5);
            result.delay = static_cast<unsigned>(number(19, 2));
            if (!result.rate) throw error(payload + 3, "zero AUPR-HDR sample rate");
            if (!result.units) throw error(payload + 6, "zero AUPR-HDR frame count");
            if (!result.samples_per_unit) throw error(payload + 10, "zero AUPR-HDR frame duration");
            const auto total = std::uint64_t{result.units} * result.samples_per_unit;
            if (!result.samples || result.samples > total) throw error(payload + 12, "invalid AUPR-HDR length");
            if (result.delay + result.samples > total) throw error(payload + 19, "invalid AUPR-HDR delay");
        } else if (id == "STRMDATA") {
            if (result.size) throw error(pos, "duplicate STRMDATA");
            if (!size) throw error(pos + 8, "empty STRMDATA");
            result.offset = payload;
            result.size = size;
        }
        pos = payload + size;
        if (pos < length) seek(pos);
    }
    if (!result.units) throw error(length, "missing AUPR-HDR");
    if (!result.size) throw error(length, "missing STRMDATA");
    seek(result.offset);
    return result;
}

// Table E.11 uses the maximum sampling frequency of the presentation.
// Individual voices and the compatible Core can run on a lower clock.
inline std::string_view hd_file_unit_error(const HdFile& file, const DtsAccessUnitResult& au) {
    const auto& hd = au.hd;
    if (hd.presentation_count > 1) return "expected one DTS-HD presentation";
    if (au.has_hd() && !hd.static_fields) return {}; // Inherits the last declaration.
    const auto& core = au.core;
    const auto core_rate = core.sample_rate * (core.extension_present && core.extension_id == 2 ? 2u : 1u);
    auto hz = core_rate;
    if (au.has_hd()) {
        const auto mask = hd.presentations[0].asset_masks[0];
        hz = hd.has_external_primary() && (mask & 1u) ? core_rate : 0;
        for (const auto& asset : std::span(hd.assets).first(hd.asset_count))
            if (mask & (1u << asset.index)) hz = std::max(hz, asset.sample_rate);
    }
    if (hz != file.rate) return "DTS-HD sample rate disagrees with AUPR-HDR";
    const auto ticks = au.has_hd() ? hd.duration_samples : core.samples + core.padding_samples();
    const auto clock = au.has_hd() ? hd.reference_clock : core.sample_rate;
    if (std::uint64_t{ticks} * file.rate != std::uint64_t{clock} * file.samples_per_unit)
        return "DTS-HD frame duration disagrees with AUPR-HDR";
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

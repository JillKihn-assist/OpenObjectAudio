// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "truehd_map.hpp"
#include "file_identity.hpp"
#include "../cli/media.hpp"
extern "C" {
#include <libavutil/crc.h>
#include <libavutil/intreadwrite.h>
}

namespace ooa::io::cache {
namespace fs = std::filesystem;

// Local, reconstructible metadata only. All fields except the marker and
// trailing CRC are little-endian 64-bit integers. No decoder state or PCM.
constexpr std::string_view marker = "OOA-TrueHD-Index";
constexpr uint64_t version = 2, header_words = 17;
constexpr uint64_t max_bytes = 256ull << 20;

inline uint32_t checksum(std::span<const uint8_t> data) {
    return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), 0, data.data(), data.size());
}

inline bool valid(const TruehdMap& m, uint64_t size) {
    if (!m.bytes || m.bytes > size || !m.coded_frames || m.coded_frames > INT64_MAX ||
        m.frames > INT64_MAX || m.extents.empty() || m.extents.front().logical ||
        (m.runs.empty() ? m.frames != 0 : m.runs.front().first != 0)) return false;
    for (size_t i = 0; i < m.extents.size(); ++i) {
        const auto [logical, physical] = m.extents[i];
        const auto end = i + 1 == m.extents.size() ? m.bytes : m.extents[i+1].logical;
        if (end <= logical || physical > size || end - logical > size - physical) return false;
    }
    for (size_t i = 0; i < m.runs.size(); ++i) {
        const auto [first, coded] = m.runs[i];
        const auto end = i + 1 == m.runs.size() ? m.frames : m.runs[i+1].first;
        if (end <= first || (coded != TruehdMap::silence &&
            (coded > m.coded_frames || end - first > m.coded_frames - coded))) return false;
    }
    return true;
}

inline std::optional<TruehdMap> load(const fs::path& path, const FileIdentity& source, uint32_t stream) {
    if (!fs::is_regular_file(fs::symlink_status(path)))
        fail(OOA_IO_ERROR, "index", "expected a regular index file");
    std::ifstream input(path, std::ios::binary);
    std::array<char, marker.size()> magic;
    if (!input.read(magic.data(), magic.size()) || std::string_view(magic.data(), magic.size()) != marker)
        fail(OOA_IO_ERROR, "index", "index path already contains an unrelated file");
    const auto length = fs::file_size(path);
    if (length > max_bytes || length < marker.size() + header_words * 8 + 4) return {};
    std::vector<uint8_t> data(length - marker.size() - 4);
    uint8_t trailer[4];
    if (!input.read(reinterpret_cast<char*>(data.data()), data.size()) ||
        !input.read(reinterpret_cast<char*>(trailer), sizeof(trailer)) ||
        AV_RL32(trailer) != checksum(data)) return {};
    size_t pos{};
    const auto word = [&] {
        const auto value = AV_RL64(data.data() + pos);
        pos += 8;
        return value;
    };
    if (word() != version || word() != source.device || word() != source.file || word() != source.bytes ||
        word() != static_cast<uint64_t>(source.modified) || word() != static_cast<uint64_t>(source.fraction) ||
        word() != static_cast<uint64_t>(source.changed) || word() != static_cast<uint64_t>(source.change_fraction) ||
        word() != stream || word() != OOA_TRUEHD_FOURTH) return {};
    TruehdMap m;
    m.stream = stream;
    const auto rate = word(), au = word();
    if (rate != 48000 || au != 40) return {};
    m.rate = static_cast<uint32_t>(rate);
    m.au_frames = static_cast<uint32_t>(au);
    m.bytes = word();
    m.coded_frames = word();
    m.frames = word();
    const auto extents = word(), runs = word();
    const auto records = data.size() - pos;
    if (records % 16 || extents > records / 16 || runs != records / 16 - extents) return {};
    m.extents.reserve(extents);
    m.runs.reserve(runs);
    for (uint64_t i = 0; i < extents; ++i) m.extents.push_back({word(), word()});
    for (uint64_t i = 0; i < runs; ++i) m.runs.push_back({word(), word()});
    if (!valid(m, source.bytes)) return {};
    return m;
}

inline void store(const fs::path& path, const FileIdentity& source, const TruehdMap& m, bool replace,
                  cli::Outputs* batch) {
    const auto size = header_words * 8 + (m.extents.size() + m.runs.size()) * 16;
    if (size + marker.size() + 4 > max_bytes)
        fail(OOA_LIMIT_EXCEEDED, "index", "TrueHD disk index exceeds 256 MiB");
    std::vector<uint8_t> data(size);
    size_t pos{};
    const auto word = [&](uint64_t value) {
        AV_WL64(data.data() + pos, value);
        pos += 8;
    };
    word(version);
    word(source.device); word(source.file); word(source.bytes);
    word(static_cast<uint64_t>(source.modified)); word(static_cast<uint64_t>(source.fraction));
    word(static_cast<uint64_t>(source.changed)); word(static_cast<uint64_t>(source.change_fraction));
    word(m.stream); word(OOA_TRUEHD_FOURTH);
    word(m.rate); word(m.au_frames); word(m.bytes); word(m.coded_frames); word(m.frames);
    word(m.extents.size()); word(m.runs.size());
    for (const auto& extent : m.extents) { word(extent.logical); word(extent.physical); }
    for (const auto& run : m.runs) { word(run.first); word(run.coded); }
    uint8_t trailer[4];
    AV_WL32(trailer, checksum(data));
    // Publish a new adjacent cache and WAV in one transaction. Filesystem
    // aliasing (case folding or Unicode normalization) must roll back both.
    std::optional<cli::Outputs> local;
    if (!batch || replace) {
        local.emplace(path, replace);
        batch = &*local;
    }
    std::ofstream file(batch->stage(path), std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.write(marker.data(), marker.size());
    file.write(reinterpret_cast<const char*>(data.data()), data.size());
    file.write(reinterpret_cast<const char*>(trailer), sizeof(trailer));
    file.close();
    if (local) local->publish();
}

inline TruehdMap get(const fs::path& input, const FileIdentity& source, uint32_t stream,
                     const fs::path& path, const ooa_api_v1& api, ooa_io_stats& stats, cli::Outputs* batch) {
    const bool replace = !path.empty() && fs::exists(fs::symlink_status(path));
    if (replace) {
        if (auto m = load(path, source, stream)) {
            stats.index_reused = 1;
            return std::move(*m);
        }
    }
    auto map = build_truehd_map(input, stream, api);
    stats.scan_bytes = map.bytes;
    if (!path.empty()) {
        source.verify(input);
        store(path, source, map, replace, batch);
    }
    return map;
}

} // namespace ooa::io::cache

// SPDX-License-Identifier: Apache-2.0
#include "wave_input.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace cli {
namespace {
using Range = std::pair<std::uint64_t, std::uint64_t>;
constexpr std::uint32_t sentinel = UINT32_MAX;

std::string read_at(std::ifstream& input, std::uint64_t offset, std::size_t count) {
    std::string bytes(count, '\0');
    input.seekg(static_cast<std::streamoff>(offset));
    if (!input.read(bytes.data(), static_cast<std::streamsize>(count)))
        throw std::runtime_error("truncated WAVE header");
    return bytes;
}

std::uint64_t little(std::string_view bytes) {
    std::uint64_t value = 0;
    for (auto it = bytes.rbegin(); it != bytes.rend(); ++it)
        value = (value << 8) | static_cast<unsigned char>(*it);
    return value;
}

void check_format(std::string_view fmt, std::uint64_t size) {
    if (size < 16 || size == 17) throw std::runtime_error("truncated WAVE format");
    const auto extra = size >= 18 ? little(fmt.substr(16, 2)) : 0;
    if (extra && extra + 18 > size) throw std::runtime_error("truncated WAVE format extension");
    const auto tag = little(fmt.substr(0, 2));
    if (tag == 0x2000) return;
    // WAVEFORMATEXTENSIBLE stores the Dolby Digital Plus subtype at byte 24.
    constexpr std::string_view eac3 = "\xaf\x87\xfb\xa7\x02\x2d\xfb\x42\xa4\xd4\x05\xcd\x93\x84\x3b\xdd";
    if (tag == 0xfffe && extra >= 22 && fmt.substr(24, 16) == eac3) return;
    throw std::runtime_error("expected an AC-3 or E-AC-3 WAVE stream");
}

std::optional<Range> scan(std::ifstream& input) {
    input.seekg(0, std::ios::end);
    const std::streamoff physical = input.tellg();
    if (physical < 0) throw std::runtime_error("cannot measure WAVE input");
    if (physical < 4) return std::nullopt;
    const auto header = read_at(input, 0, static_cast<std::size_t>(std::min<std::streamoff>(12, physical)));
    const bool rf64 = header.starts_with("RF64");
    if (!rf64 && !header.starts_with("RIFF")) return std::nullopt;
    if (header.size() < 12) throw std::runtime_error("truncated RIFF header");
    if (!header.ends_with("WAVE")) return std::nullopt;

    const auto form_end = [&](std::uint64_t size) {
        if (size < 4 || size > static_cast<std::uint64_t>(physical) - 8)
            throw std::runtime_error("invalid WAVE form size");
        return size + 8;
    };
    const auto size32 = little(header.substr(4, 4));
    if (!rf64 && size32 == sentinel) throw std::runtime_error("RIFF size requires RF64");
    std::uint64_t end = size32 == sentinel ? static_cast<std::uint64_t>(physical) : form_end(size32);
    std::map<std::string, std::uint64_t> sizes;
    std::optional<Range> data;
    bool format = false;
    std::uint64_t offset = 12;
    for (unsigned chunks = 0; offset < end; ++chunks) {
        if (chunks == 65536) throw std::runtime_error("WAVE chunk limit exceeded");
        if (end - offset < 8) throw std::runtime_error("truncated WAVE chunk header");
        const auto chunk = read_at(input, offset, 8);
        const auto id = chunk.substr(0, 4);
        if (rf64 && chunks == 0 && id != "ds64") throw std::runtime_error("RF64 requires a leading ds64");
        auto size = little(chunk.substr(4));
        if (size == sentinel) {
            auto entry = sizes.extract(id);
            if (!entry) throw std::runtime_error("missing RF64 chunk size");
            size = entry.mapped();
        }
        const auto payload = offset + 8;
        const auto remaining = end - payload;
        if (size > remaining || (size == remaining && (size & 1)))
            throw std::runtime_error("WAVE chunk or padding exceeds form");
        offset = payload + size + (size & 1);

        if (id == "ds64") {
            if (!rf64 || chunks != 0 || size < 28) throw std::runtime_error("invalid WAVE ds64");
            const auto ds = read_at(input, payload, 28);
            if (size32 == sentinel) {
                end = form_end(little(ds.substr(0, 8)));
                if (offset > end) throw std::runtime_error("ds64 exceeds RF64 form");
            }
            sizes.emplace("data", little(ds.substr(8, 8)));
            const auto entries = little(ds.substr(24));
            if (entries > 4096 || entries > (size - 28) / 12)
                throw std::runtime_error("invalid RF64 size table");
            for (std::uint64_t i = 0; i < entries; ++i) {
                const auto row = read_at(input, payload + 28 + i * 12, 12);
                const auto key = row.substr(0, 4);
                if (key == "ds64" || !sizes.emplace(key, little(row.substr(4))).second)
                    throw std::runtime_error("ambiguous RF64 size table");
            }
        } else if (id == "fmt ") {
            if (format) throw std::runtime_error("multiple WAVE formats");
            check_format(read_at(input, payload, static_cast<std::size_t>(std::min<std::uint64_t>(40, size))), size);
            format = true;
        } else if (id == "data") {
            if (data) throw std::runtime_error("multiple WAVE data chunks");
            data.emplace(payload, size);
        }
    }
    if (!format || !data || !data->second) throw std::runtime_error("missing WAVE format or audio");
    return data;
}
} // namespace

std::optional<std::pair<std::uint64_t, std::uint64_t>> wave_audio_range(std::ifstream& input) {
    input.clear();
    std::optional<Range> result;
    try {
        result = scan(input);
    } catch (...) {
        input.clear();
        input.seekg(0);
        throw;
    }
    if (!input.seekg(0)) throw std::runtime_error("cannot rewind WAVE input");
    return result;
}

} // namespace cli

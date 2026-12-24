// SPDX-License-Identifier: Apache-2.0
#include "wave_input.hpp"
#include "../byte_order.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace cli {
namespace {
using namespace std::literals;
constexpr std::uint32_t sentinel = UINT32_MAX;

std::string read_at(std::ifstream& input, std::uint64_t offset, std::size_t count) {
    std::string bytes(count, '\0');
    input.seekg(static_cast<std::streamoff>(offset));
    if (!input.read(bytes.data(), static_cast<std::streamsize>(count)))
        throw std::runtime_error("truncated WAVE header");
    return bytes;
}

template<class T>
T integer(std::string_view bytes, std::size_t offset = 0, bool big = false) {
    const auto* field = reinterpret_cast<const std::uint8_t*>(bytes.data() + offset);
    return big ? ooa::read_be<T>(field) : ooa::read_le<T>(field);
}

void read_format(WaveInput& wave, std::string_view fmt, std::uint64_t size, bool rifx) {
    // WAVEFORMAT ends at nBlockAlign. PCMWAVEFORMAT adds wBitsPerSample,
    // and WAVEFORMATEX adds cbSize followed by the extension.
    if (size < 14 || size == 15 || size == 17) throw std::runtime_error("truncated WAVE format");
    if (rifx && size >= 18) throw std::runtime_error("unsupported RIFX WAVEFORMATEX");
    const auto extra = size >= 18 ? integer<std::uint16_t>(fmt, 16) : 0u;
    if (extra && extra + 18 > size) throw std::runtime_error("truncated WAVE format extension");
    wave.tag = integer<std::uint16_t>(fmt, 0, rifx);
    wave.channels = integer<std::uint16_t>(fmt, 2, rifx);
    wave.sample_rate = integer<std::uint32_t>(fmt, 4, rifx);
    wave.block_align = integer<std::uint16_t>(fmt, 12, rifx);
    wave.bits_per_sample = size == 14 ? 8 : integer<std::uint16_t>(fmt, 14, rifx);
    if (!wave.sample_rate || wave.sample_rate > INT32_MAX) throw std::runtime_error("invalid WAVE sample rate");
    if (wave.tag != 0xfffe) return;
    if (extra < 22) throw std::runtime_error("truncated WAVE extensible format");

    // The media subtype embeds a RIFF tag. B-format defines PCM and IEEE float
    // subtypes in a separate namespace. Dolby also registers dedicated GUIDs.
    const auto subtype = fmt.substr(24, 16);
    const auto tag = integer<std::uint16_t>(subtype);
    constexpr auto media = "\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"sv;
    constexpr auto b_format = "\x00\x00\x21\x07\xd3\x11\x86\x44\xc8\xc1\xca\x00\x00\x00"sv;
    if (subtype.substr(2) == media || ((tag == 1 || tag == 3) && subtype.substr(2) == b_format))
        wave.tag = tag;
    else if (subtype == "\x2c\x80\x6d\xe0\x46\xdb\xcf\x11\xb4\xd1\x00\x80\x5f\x6c\xbb\xea"sv)
        wave.tag = 0x2000;
    else
        wave.eac3 = subtype == "\xaf\x87\xfb\xa7\x02\x2d\xfb\x42\xa4\xd4\x05\xcd\x93\x84\x3b\xdd"sv;
}

std::optional<WaveInput> scan(std::ifstream& input) {
    input.seekg(0, std::ios::end);
    const std::streamoff physical = input.tellg();
    if (physical < 0) throw std::runtime_error("cannot measure WAVE input");
    if (physical < 4) return std::nullopt;
    const auto header = read_at(input, 0, static_cast<std::size_t>(std::min<std::streamoff>(12, physical)));
    const bool rf64 = header.starts_with("RF64") || header.starts_with("BW64");
    const bool rifx = header.starts_with("RIFX");
    if (!rf64 && !rifx && !header.starts_with("RIFF")) return std::nullopt;
    if (header.size() < 12) throw std::runtime_error("truncated RIFF header");
    if (!header.ends_with("WAVE")) return std::nullopt;

    const auto form_end = [&](std::uint64_t size) {
        if (size < 4 || size > static_cast<std::uint64_t>(physical) - 8)
            throw std::runtime_error("invalid WAVE form size");
        return size + 8;
    };
    const auto size32 = integer<std::uint32_t>(header, 4, rifx);
    if (!rf64 && size32 == sentinel) throw std::runtime_error("RIFF size requires RF64");
    std::uint64_t end = size32 == sentinel ? static_cast<std::uint64_t>(physical) : form_end(size32);
    std::map<std::string, std::uint64_t> sizes;
    WaveInput wave;
    wave.big_endian = rifx;
    bool format = false;
    std::uint64_t offset = 12;
    for (unsigned chunks = 0; offset < end; ++chunks) {
        if (chunks == 65536) throw std::runtime_error("WAVE chunk limit exceeded");
        if (end - offset < 8) throw std::runtime_error("truncated WAVE chunk header");
        const auto chunk = read_at(input, offset, 8);
        const auto id = chunk.substr(0, 4);
        if (rf64 && chunks == 0 && id != "ds64") throw std::runtime_error("RF64 requires a leading ds64");
        std::uint64_t size = integer<std::uint32_t>(chunk, 4, rifx);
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
                end = form_end(integer<std::uint64_t>(ds));
                if (offset > end) throw std::runtime_error("ds64 exceeds RF64 form");
            }
            sizes.emplace("data", integer<std::uint64_t>(ds, 8));
            wave.samples = integer<std::uint64_t>(ds, 16);
            const auto entries = integer<std::uint32_t>(ds, 24);
            if (entries > 4096 || entries > (size - 28) / 12)
                throw std::runtime_error("invalid RF64 size table");
            for (std::uint64_t i = 0; i < entries; ++i) {
                const auto row = read_at(input, payload + 28 + i * 12, 12);
                const auto key = row.substr(0, 4);
                if (key == "ds64" || !sizes.emplace(key, integer<std::uint64_t>(row, 4)).second)
                    throw std::runtime_error("ambiguous RF64 size table");
            }
        } else if (id == "fmt ") {
            if (format) throw std::runtime_error("multiple WAVE formats");
            const auto bytes = static_cast<std::size_t>(std::min<std::uint64_t>(40, size));
            read_format(wave, read_at(input, payload, bytes), size, rifx);
            format = true;
        } else if (id == "fact" && !wave.samples && size >= 4) {
            const auto samples = integer<std::uint32_t>(read_at(input, payload, 4), 0, rifx);
            if (!rf64 || samples != sentinel) wave.samples = samples;
        } else if (id == "data") {
            if (wave.offset) throw std::runtime_error("multiple WAVE data chunks");
            wave.offset = payload;
            wave.size = size;
        }
    }
    if (!format || !wave.offset) throw std::runtime_error("missing WAVE format or audio");
    return wave;
}
} // namespace

std::optional<WaveInput> wave_input(std::ifstream& input) {
    input.clear();
    std::optional<WaveInput> result;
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

std::optional<std::pair<std::uint64_t, std::uint64_t>> wave_audio_range(std::ifstream& input) {
    const auto wave = wave_input(input);
    if (!wave) return std::nullopt;
    if (wave->tag != 0x2000 && !wave->eac3) throw std::runtime_error("expected an AC-3 or E-AC-3 WAVE stream");
    if (!wave->size) throw std::runtime_error("empty WAVE audio");
    return std::pair{wave->offset, wave->size};
}

} // namespace cli

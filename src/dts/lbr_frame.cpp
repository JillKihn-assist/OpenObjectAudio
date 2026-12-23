// SPDX-License-Identifier: Apache-2.0
#include "lbr_frame.hpp"

#include <algorithm>
#include <numeric>
#include <string_view>

namespace ooa::dts::lbr {
using namespace std::string_view_literals;

// TS 102 114 §9.3. The initialization fields are little-endian.
// The two 20-bit bitrates share the byte holding their high nibbles.
Initialization read_initialization(std::span<const std::uint8_t, 16> header) {
    constexpr unsigned rates[]{8000, 16000, 32000, 0, 0, 22050, 44100, 0, 0, 0, 12000, 24000, 48000};
    const auto word = [&](unsigned i) { return header[i] | (unsigned{header[i + 1]} << 8); };
    const auto code = header[5];
    const unsigned high = header[11];
    return {code < std::size(rates) ? rates[code] : 0u, word(6), word(8), header[10],
            word(12) | ((high & 15) << 16), word(14) | ((high >> 4) << 16)};
}

namespace {
struct Chunk {
    unsigned id;
    Bytes data;
};

// Section 9.4.2. The length is big endian even though fields inside
// the audio chunks are little endian.
Chunk take_chunk(Bytes& input) {
    const unsigned tag = input.front();
    const unsigned header = tag & 0x80 ? 3 : 2;
    if (input.size() < header) {
        // §9.8 allows the last null chunk to omit its length. Either
        // header form can be followed by just the remaining zero fill.
        if ((tag & 127) || !std::ranges::all_of(input.subspan(1), [](auto b) { return b == 0; }))
            throw "truncated_dts_lbr_chunk_header"sv;
        input = {};
        return {};
    }
    const unsigned size = header == 3 ? (unsigned{input[1]} << 8) | input[2] : input[1];
    if (size > input.size() - header) throw "truncated_dts_lbr_chunk"sv;
    const auto payload = input.subspan(header, size);
    input = input.subspan(header + size);
    return {tag & 127, payload};
}

} // namespace

Chunks frame_chunks(Bytes data, unsigned pair_count) {
    if (data.empty()) throw "truncated_dts_lbr_frame"sv;
    const auto frame = data;
    auto [id, payload] = take_chunk(data);
    if (id != 4 && id != 6) throw "invalid_dts_lbr_frame_id"sv;
    if (!std::ranges::all_of(data, [](auto b) { return b == 0; }))
        throw "unsupported_dts_lbr_trailing_data"sv;
    if (id == 4) {
        if (payload.size() < 2) throw "truncated_dts_lbr_checksum"sv;
        const unsigned check = (unsigned{payload[0]} << 8) | payload[1];
        const auto header = frame.first(frame.size() - data.size() - payload.size());
        payload = payload.subspan(2);
        const auto sum = std::accumulate(header.begin(), header.end(), 0u);
        if ((std::accumulate(payload.begin(), payload.end(), sum) & 0xffff) != check)
            throw "invalid_dts_lbr_checksum"sv;
    }
    Chunks chunks{};
    while (!payload.empty()) {
        const auto chunk = take_chunk(payload);
        const unsigned key = chunk.id;
        if (key == 0 || key == 1 || key == 12 || key == 13) continue;
        if (key >= 48 && key < 112) {
            if ((key & 15) >= pair_count) throw "invalid_dts_lbr_pair"sv;
        } else if (key != 10 && key != 11 && key != 14 && (key < 16 || key > 27)) {
            throw "unsupported_dts_lbr_chunk"sv;
        }
        if (chunk.data.empty() || !chunks[key].empty()) throw "invalid_dts_lbr_chunk"sv;
        chunks[key] = chunk.data;
    }
    return chunks;
}
namespace {
// Clause 9.3 packs audio chunk fields least significant bit first.
class LsbBits {
public:
    explicit LsbBits(Bytes data) noexcept : data_(data) {}
    std::size_t remaining() const noexcept { return data_.size() * 8 - pos_; }
    unsigned read(unsigned width) {
        if (remaining() < width) throw "truncated_dts_lbr_downmix_coefficients"sv;
        unsigned value{};
        for (unsigned i = 0; i < width; ++i, ++pos_)
            value |= unsigned((data_[pos_ / 8] >> (pos_ % 8)) & 1) << i;
        return value;
    }

private:
    Bytes data_;
    std::size_t pos_{};
};
} // namespace

DownmixCoefficients read_downmix_coefficients(Bytes ecs, unsigned channels, bool lfe, bool multichannel) {
    // nChannels - 4 scales in the multichannel case. The printed table
    // has no definition of LBR_FLAG_CS_IS_LAST_DOWNMIX in Table 9-6, so
    // all four contribution coefficients are present.
    const unsigned scales = channels - (multichannel ? 4 : 0);
    if (channels > 15 || scales < 1 || scales > channels)
        throw "unsupported_dts_lbr_downmix_channels"sv;
    LsbBits bits(ecs);
    DownmixCoefficients result;
    result.contributor_a = bits.read(4);
    result.contributor_b = bits.read(4);
    // The printed condition `n + (multi)?0:2` binds as `(n + multi)?0:2`
    // and would always drop B. Read it as n + (multi ? 0 : 2).
    result.has_contributor_b = result.contributor_b < channels + lfe + (multichannel ? 0 : 2);
    for (unsigned c = 0; c < 4; ++c) {
        const auto index = bits.read(6);
        if (index > 61) throw "invalid_dts_lbr_downmix_contribution"sv; // Table 9-57 stops at 61.
        result.contribution.push_back(index);
    }
    result.per_channel = bits.read(1);
    for (unsigned c = 0; c < (result.per_channel ? scales : 1u); ++c)
        result.scaling.push_back(bits.read(5));
    if (!result.per_channel) result.scaling.resize(scales, result.scaling.front());
    const auto padding = static_cast<unsigned>(bits.remaining());
    if (padding > 7 || bits.read(padding)) throw "invalid_dts_lbr_downmix_padding"sv;
    return result;
}

double downmix_gain_db(unsigned index) noexcept {
    if (!index) return -200;
    if (index <= 41) return -0.5 * (index - 1);
    return -double(index - 21);
}

} // namespace ooa::dts::lbr

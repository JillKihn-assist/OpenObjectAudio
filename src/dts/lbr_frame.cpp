// SPDX-License-Identifier: Apache-2.0
#include "lbr_frame.hpp"
#include "hd_layout.hpp"

#include <ooa/bit_reader.hpp>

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

DownmixCoefficients read_downmix_coefficients(Bytes ecs, const Initialization& init) {
    // Table 9-38 counts nChannels without the separately coded LFE.
    // Table 9-6 supplies one LFE flag and no way to signal LFE2.
    const bool lfe = init.flags & 2;
    const auto total = exss_speaker_count(init.groups);
    if (init.groups & 0x1000) throw "unsupported_dts_lbr_downmix_channels"sv;
    if (lfe != bool(init.groups & 8)) throw "invalid_dts_lbr_lfe_flag"sv;
    const auto channels = total - lfe;
    if (channels <= 4 || channels > 15) throw "unsupported_dts_lbr_downmix_channels"sv;

    // Multichannel ECS fields are uimsbf in TS 102 114 V1.3.1 §9.4.10.
    // Keep the LBR audio and stereo replacement readers independent.
    BitReader bits(ecs);
    const auto read = [&](unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated_dts_lbr_downmix_coefficients"sv;
        return static_cast<unsigned>(value);
    };
    DownmixCoefficients result;
    result.contributor_a = read(4);
    result.contributor_b = read(4);
    // Only B can be absent. In the multichannel branch the limit is
    // nFullbandChannels + (bMultichannelDownMix ? 0 : 2).
    if (result.contributor_a >= total) throw "invalid_dts_lbr_downmix_contributor"sv;
    result.has_contributor_b = result.contributor_b < total;
    for (auto& index : result.contribution) {
        index = read(6);
        if (index > 61) throw "invalid_dts_lbr_downmix_contribution"sv;
    }
    result.per_channel = read(1);
    if (result.per_channel) {
        result.scaling.resize(channels - 4);
        for (auto& index : result.scaling) index = read(5);
    } else {
        result.scaling.assign(channels - 4, read(5));
    }
    const auto padding = static_cast<unsigned>(bits.remaining_bits());
    if (padding > 7 || read(padding)) throw "invalid_dts_lbr_downmix_padding"sv;
    return result;
}

double downmix_gain_db(unsigned index) noexcept {
    if (!index) return -200;
    if (index <= 41) return (1.0 - index) * 0.5;
    // V1.4.1 Table 9-57 includes index 55 (-34 dB), omitted in V1.6.1.
    return -double(index - 21);
}

} // namespace ooa::dts::lbr

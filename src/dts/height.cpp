// SPDX-License-Identifier: Apache-2.0
#include "height.hpp"
#include "crc.hpp"

#include <ooa/bit_reader.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <utility>

namespace ooa::dts {
namespace {
using Bytes = std::span<const std::uint8_t>;
using Plane = std::array<std::int32_t, 512>;

struct Fields {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw std::string_view("truncated_dts_height_data");
        return static_cast<unsigned>(value);
    }

    void finish(std::string_view error) {
        if (bits.remaining_bits() > 7 || read(static_cast<unsigned>(bits.remaining_bits())))
            throw error;
    }
};

std::int32_t signed_code(unsigned value) {
    const auto magnitude = static_cast<std::int32_t>(value >> 1);
    return (value & 1) ? -magnitude - 1 : magnitude;
}

std::int32_t checked(std::int64_t sample) {
    if (!std::in_range<std::int32_t>(sample))
        throw std::string_view("dts_height_overflow");
    return static_cast<std::int32_t>(sample);
}

struct Predictor {
    unsigned adaptive{}, fixed{};
    std::array<std::int32_t, 15> coefficients{};
};

struct ChannelSet {
    std::array<unsigned, 4> order{0, 1, 2, 3};
    std::array<std::int32_t, 2> pair_gain{};
    std::array<Predictor, 4> predictors{};
    unsigned max_order{};
};

// TS 102 114 V1.6.1 §8.5.4, pp. 145–146. The midpoint tanh formula
// reproduces all 127 positive Q16 entries of the reflection table.
void read_coefficients(Fields& fields, Predictor& predictor) {
    auto& coefficients = predictor.coefficients;
    for (unsigned i = 0; i < predictor.adaptive; ++i) {
        const auto index = signed_code(fields.read(8));
        if (index == -128) throw std::string_view("invalid_dts_height_reflection");
        const auto magnitude = index == 0 ? 0 : static_cast<std::int32_t>(
            std::lround(65536 * std::tanh((std::abs(index) + 0.5) / 32)));
        const auto reflection = index < 0 ? -magnitude : magnitude;
        const auto previous = coefficients;
        for (unsigned j = 0; j < i; ++j) {
            const auto product = std::int64_t{reflection} * previous[i - 1 - j];
            coefficients[j] = static_cast<std::int32_t>(previous[j] + ((product + 32768) >> 16));
        }
        coefficients[i] = reflection;
    }
}

// Table 8-4, one independent full-band channel set without a mapping matrix.
ChannelSet read_set(Bytes header, const DtsXllFrame& xll) {
    Fields fields{BitReader(header)};
    fields.read(10); // Header size.
    const auto channels = fields.read(4) + 1;
    if (channels != 4 || fields.read(channels) != 0xf)
        throw std::string_view("unsupported_dts_height_residuals");
    const auto resolution = fields.read(5) + 1;
    const auto storage = fields.read(5) + 1;
    const auto frequency = fields.read(4);
    // Interpolation, replacement and explicit mapping flags must be zero.
    if (resolution != 24 || storage != 24 || frequency != 12 || fields.read(2 + 2 + 1))
        throw std::string_view("unsupported_dts_height_set");
    ChannelSet set;
    if (fields.read(1)) {
        unsigned seen{};
        for (auto& channel : set.order) {
            channel = fields.read(2);
            const unsigned mask = 1U << channel;
            if (seen & mask) throw std::string_view("invalid_dts_height_order");
            seen |= mask;
        }
        for (auto& gain : set.pair_gain)
            if (fields.read(1)) gain = signed_code(fields.read(7));
    }
    for (auto& p : set.predictors) {
        p.adaptive = fields.read(4);
        set.max_order = std::max(set.max_order, p.adaptive);
    }
    if (set.max_order > xll.samples_per_segment)
        throw std::string_view("invalid_dts_height_predictor");
    for (auto& p : set.predictors)
        if (!p.adaptive) p.fixed = fields.read(2);
    for (auto& p : set.predictors) read_coefficients(fields, p);
    if (xll.scalable_lsb && (fields.read(xll.segment_size_bits) || fields.read(16) || fields.read(16)))
        throw std::string_view("unsupported_dts_height_lsb");
    fields.finish("invalid_dts_height_set_padding");
    return set;
}

struct Coding {
    bool rice{};
    unsigned isolated{}, initial{}, residual{};

    unsigned allocation(Fields& fields) const {
        const auto code = fields.read(5);
        return !rice && code ? code + 1 : code;
    }

    std::int32_t sample(Fields& fields, unsigned width) const {
        if (!rice) return signed_code(fields.read(width));
        unsigned quotient{};
        while (!fields.read(1)) {
            if (quotient == (std::numeric_limits<unsigned>::max() >> width))
                throw std::string_view("dts_height_rice_overflow");
            ++quotient;
        }
        return signed_code((quotient << width) | fields.read(width));
    }
};

// §§8.5.2.2–3. The common mode shares both entropy parameters and the
// number of warm-up samples. Only the first segment has warm-up samples.
struct Segment {
    bool common{};
    std::array<Coding, 4> coding{};

    void decode(Bytes data, const ChannelSet& set, HeightResult& output,
                unsigned start, unsigned count) {
        Fields fields{BitReader(data)};
        if (!start || !fields.read(1)) {
            common = fields.read(1) != 0;
            auto active = std::span(coding).first(common ? 1 : 4);
            for (auto& code : active) {
                code.rice = fields.read(1) != 0;
                code.isolated = !common && code.rice && fields.read(1) ? fields.read(5) + 1 : 0;
            }
            for (auto& code : active) {
                if (!start) code.initial = code.allocation(fields);
                code.residual = code.allocation(fields);
            }
        }
        for (unsigned ch = 0; ch < 4; ++ch) {
            const auto& code = coding[common ? 0 : ch];
            const auto warmup = start ? 0 : common ? set.max_order : set.predictors[ch].adaptive;
            auto samples = std::span(output.pcm[set.order[ch]]).subspan(start, count);
            for (auto& sample : samples.first(warmup))
                sample = code.sample(fields, code.initial);
            samples = samples.subspan(warmup);
            if (!code.isolated) {
                for (auto& sample : samples) sample = code.sample(fields, code.residual);
                continue;
            }
            std::array<bool, 256> isolated{};
            const auto width = static_cast<unsigned>(std::bit_width(count - 1));
            const auto locations = fields.read(width);
            for (unsigned i = 0; i < locations; ++i) {
                const auto position = fields.read(width);
                if (position >= samples.size() || isolated[position])
                    throw std::string_view("invalid_dts_height_location");
                isolated[position] = true;
            }
            for (unsigned i = 0; i < samples.size(); ++i)
                samples[i] = isolated[i] ? signed_code(fields.read(code.isolated))
                                         : code.sample(fields, code.residual);
        }
        fields.finish("invalid_dts_height_segment_padding");
    }
};

// §§8.5.3–5. Predictor history spans segments within this frame. At order
// ≤15 the Q16 coefficient one-norm is bounded by 2^31, so the dot product
// with signed 32-bit residuals fits in a signed 64-bit accumulator.
void reconstruct(const Predictor& predictor, Plane& samples) {
    for (unsigned pass = 0; pass < predictor.fixed; ++pass)
        for (unsigned i = 1; i < samples.size(); ++i)
            samples[i] = checked(std::int64_t{samples[i]} + samples[i - 1]);
    if (!predictor.adaptive) return;
    for (unsigned i = predictor.adaptive; i < samples.size(); ++i) {
        std::int64_t dot{};
        for (unsigned k = 0; k < predictor.adaptive; ++k)
            dot += std::int64_t{samples[i - 1 - k]} * predictor.coefficients[k];
        const auto prediction = std::clamp<std::int64_t>((dot + 32768) >> 16, -8388608, 8388607);
        samples[i] = checked(samples[i] - prediction);
    }
}

void decode_segments(Bytes data, const DtsXllFrame& xll, const ChannelSet& set, HeightResult& result) {
    // §8.4.2. The extra set has its own NAVI and inherits the common segment width.
    const auto navi_bytes = (xll.segment_size_bits * xll.segments + 7) / 8 + 2;
    if (navi_bytes > data.size()) throw std::string_view("short_dts_height_navi");
    if (!valid_crc(data.first(navi_bytes))) throw std::string_view("dts_height_navi_crc");
    Fields navi{BitReader(data.first(navi_bytes - 2))};
    data = data.subspan(navi_bytes);
    Segment state;
    for (unsigned i = 0; i < xll.segments; ++i) {
        const auto code = navi.read(xll.segment_size_bits);
        if (code >= data.size()) throw std::string_view("invalid_dts_height_segment_size");
        const auto length = static_cast<std::size_t>(code) + 1;
        state.decode(data.first(length), set, result, i * xll.samples_per_segment, xll.samples_per_segment);
        data = data.subspan(length);
    }
    navi.finish("invalid_dts_height_navi_padding");
    if (data.size() < 2 || data.size() > 5 ||
        !std::all_of(data.begin(), data.end(), [](auto byte) { return byte == 0; }))
        throw std::string_view("invalid_dts_height_trailer");

    for (unsigned ch = 0; ch < 4; ++ch) reconstruct(set.predictors[ch], result.pcm[set.order[ch]]);
    for (unsigned pair = 0; pair < 2; ++pair) {
        const auto gain = set.pair_gain[pair];
        const auto& base = result.pcm[set.order[2 * pair]];
        auto& other = result.pcm[set.order[2 * pair + 1]];
        for (unsigned i = 0; i < base.size(); ++i) {
            const auto sample = other[i] + ((std::int64_t{gain} * base[i] + 4) >> 3);
            if (sample < -8388608 || sample > 8388607 || base[i] < -8388608 || base[i] > 8388607)
                throw std::string_view("dts_height_pcm_range");
            other[i] = static_cast<std::int32_t>(sample);
        }
    }
}
} // namespace

HeightResult decode_height(const DtsHdAsset& asset, Bytes exss) noexcept try {
    const auto& xll = asset.xll;
    if (xll.aligned_tail_word != 0x02000850) return {};
    if (xll.channel_sets != 2 || xll.samples_per_segment < 2 || xll.samples_per_segment > 256 ||
        xll.samples_per_segment * xll.segments != 512 || xll.band_crc || xll.fixed_lsb_width)
        return {false, "unsupported_dts_height_frame"};
    if (xll.aligned_tail_offset > exss.size() ||
        xll.aligned_tail_bytes > exss.size() - xll.aligned_tail_offset)
        return {false, "short_dts_height_extension"};
    const auto tail = exss.subspan(xll.aligned_tail_offset, xll.aligned_tail_bytes);
    // Only this envelope has a verified four-channel binding. Its first
    // 19 bytes including sync are protected by a CRC16, followed by 0x02.
    constexpr std::array<std::uint8_t, 15> binding{
        0x28, 0x4b, 0xfa, 0x71, 0x0d, 0x62, 0x02, 0xfa, 0x02, 0xdc, 0x13, 0x71, 0x0d, 0xc8, 0x37};
    if (tail.size() < 22 || tail.size() % 4) return {false, "invalid_dts_height_envelope_size"};
    if (!valid_crc(tail.first(21))) return {false, "dts_height_envelope_crc"};
    if (!std::equal(binding.begin(), binding.end(), tail.begin() + 4) || tail[21] != 2)
        return {false, "unsupported_dts_height_envelope"};

    const auto data = tail.subspan(22);
    Fields size{BitReader(data)};
    const auto bytes = size.read(10) + 1;
    if (bytes < 4 || bytes > data.size()) return {false, "invalid_dts_height_set_size"};
    if (!valid_crc(data.first(bytes))) return {false, "dts_height_set_crc"};
    const auto set = read_set(data.first(bytes - 2), xll);
    HeightResult result;
    decode_segments(data.subspan(bytes), xll, set, result);
    result.present = true;
    return result;
} catch (std::string_view error) {
    return {false, error};
}

} // namespace ooa::dts

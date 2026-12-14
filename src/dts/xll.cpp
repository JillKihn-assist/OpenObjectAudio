// SPDX-License-Identifier: Apache-2.0
#include "xll.hpp"
#include "crc.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <utility>

namespace ooa::dts::xll {
namespace {
std::int32_t signed_code(unsigned value) {
    const auto magnitude = static_cast<std::int32_t>(value >> 1);
    return (value & 1) ? -magnitude - 1 : magnitude;
}

std::int32_t checked(std::int64_t sample) {
    if (!std::in_range<std::int32_t>(sample))
        throw std::string_view("dts_xll_overflow");
    return static_cast<std::int32_t>(sample);
}

// TS 102 114 V1.6.1 §8.5.4, pp. 145–146. The midpoint tanh formula
// reproduces all 127 positive Q16 entries of the reflection table.
void read_coefficients(Fields& fields, Predictor& predictor) {
    auto& coefficients = predictor.coefficients;
    for (unsigned i = 0; i < predictor.adaptive; ++i) {
        const auto index = signed_code(fields.read(8));
        if (index == -128) throw std::string_view("invalid_dts_xll_reflection");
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

struct Coding {
    bool rice{};
    unsigned isolated{}, initial{}, residual{};

    unsigned allocation(Fields& fields, unsigned width) const {
        const auto code = fields.read(width);
        return !rice && code ? code + 1 : code;
    }

    std::int32_t sample(Fields& fields, unsigned width) const {
        if (!rice) return signed_code(fields.read(width));
        unsigned quotient{};
        while (!fields.read(1)) {
            if (quotient == (std::numeric_limits<unsigned>::max() >> width))
                throw std::string_view("dts_xll_rice_overflow");
            ++quotient;
        }
        return signed_code((quotient << width) | fields.read(width));
    }
};

// §§8.5.2.2–3. The common mode shares both entropy parameters and the
// number of warm-up samples. Only the first segment has warm-up samples.
struct Segment {
    bool common{};
    std::array<Coding, 16> coding{};

    void decode(Bytes data, const ChannelSet& set, unsigned start, unsigned count) {
        Fields fields{BitReader(data)};
        if (!start || !fields.read(1)) {
            common = fields.read(1) != 0;
            auto active = std::span(coding).first(common ? 1 : set.channels);
            for (auto& code : active) {
                code.rice = fields.read(1) != 0;
                code.isolated = !common && code.rice && fields.read(1)
                    ? fields.read(set.allocation_bits) + 1 : 0;
            }
            for (auto& code : active) {
                if (!start) code.initial = code.allocation(fields, set.allocation_bits);
                code.residual = code.allocation(fields, set.allocation_bits);
            }
        }
        for (unsigned ch = 0; ch < set.channels; ++ch) {
            const auto& code = coding[common ? 0 : ch];
            const auto warmup = start ? 0 : common ? set.max_order : set.predictors[ch].adaptive;
            auto samples = set.pcm[set.order[ch]].subspan(start, count);
            for (auto& sample : samples.first(warmup))
                sample = code.sample(fields, code.initial);
            samples = samples.subspan(warmup);
            if (!code.isolated) {
                for (auto& sample : samples) sample = code.sample(fields, code.residual);
                continue;
            }
            std::array<bool, 512> isolated{};
            const auto width = static_cast<unsigned>(std::bit_width(count - 1));
            const auto locations = fields.read(width);
            for (unsigned i = 0; i < locations; ++i) {
                const auto position = fields.read(width);
                if (position >= samples.size() || isolated[position])
                    throw std::string_view("invalid_dts_xll_location");
                isolated[position] = true;
            }
            for (unsigned i = 0; i < samples.size(); ++i)
                samples[i] = isolated[i] ? signed_code(fields.read(code.isolated))
                                         : code.sample(fields, code.residual);
        }
        fields.finish("invalid_dts_xll_segment_padding");
    }
};

// §§8.5.3–5. Predictor history spans segments within this frame. At order
// ≤15 the Q16 coefficient one-norm is bounded by 2^31, so the dot product
// with signed 32-bit residuals fits in a signed 64-bit accumulator.
void reconstruct(const Predictor& predictor, std::span<std::int32_t> samples) {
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

// §8.5.5. Use the coded order for pairs. Each plane is already stored
// at its original channel index, including any unpaired final channel.
void restore(const ChannelSet& set) {
    const auto limit = 1 << (set.bits - 1);
    for (unsigned ch = 0; ch < set.channels; ++ch) {
        auto samples = set.pcm[set.order[ch]];
        reconstruct(set.predictors[ch], samples);
        if (ch % 2) {
            const auto base = set.pcm[set.order[ch - 1]];
            const auto gain = set.pair_gain[ch / 2];
            for (unsigned i = 0; i < base.size(); ++i)
                samples[i] = checked(samples[i] + ((std::int64_t{gain} * base[i] + 4) >> 3));
        }
        for (const auto sample : samples)
            if (sample < -limit || sample >= limit) throw std::string_view("dts_xll_pcm_range");
    }
}
} // namespace

// TS 102 114 Table 8-4. The input cursor advances by the protected header.
ChannelSet read_set(Bytes& data, const DtsXllFrame& frame, unsigned sample_rate, Carrier carrier) {
    Fields prefix{BitReader(data)};
    const auto bytes = prefix.read(10) + 1;
    if (bytes < 4 || bytes > data.size()) throw std::string_view("invalid_dts_xll_set_size");
    const auto header = data.first(bytes);
    if (!valid_crc(header)) throw std::string_view("dts_xll_set_crc");
    data = data.subspan(bytes);
    Fields fields{BitReader(header.first(bytes - 2))};
    fields.read(10);
    ChannelSet set;
    set.channels = fields.read(4) + 1;
    if (fields.read(set.channels) != (1U << set.channels) - 1)
        throw std::string_view("unsupported_dts_xll_residuals");
    set.bits = fields.read(5) + 1;
    const auto storage = fields.read(5) + 1;
    const auto frequency = fields.read(4);
    // Table 8-5. A set must match the clock directly. Interpolation,
    // replacement sets and explicit mapping matrices are outside this profile.
    if ((set.bits != 16 && set.bits != 24) || storage != set.bits ||
        rates[frequency] != sample_rate || sample_rate > 96000 || fields.read(2 + 2 + 1))
        throw std::string_view("unsupported_dts_xll_set");
    set.allocation_bits = storage == 16 && frame.channel_sets == 1 ? 4 : 5;
    const bool reorder = fields.read(1);
    const auto order_bits = static_cast<unsigned>(std::bit_width(set.channels - 1));
    unsigned seen{};
    for (unsigned ch = 0; ch < set.channels; ++ch) {
        const auto original = reorder ? fields.read(order_bits) : ch;
        if (original >= set.channels || (seen & (1U << original)))
            throw std::string_view("invalid_dts_xll_order");
        seen |= 1U << original;
        set.order[ch] = original;
    }
    if (reorder)
        for (auto& gain : std::span(set.pair_gain).first(set.channels / 2))
            if (fields.read(1)) gain = signed_code(fields.read(7));
    auto predictors = std::span(set.predictors).first(set.channels);
    for (auto& p : predictors) {
        p.adaptive = fields.read(4);
        set.max_order = std::max(set.max_order, p.adaptive);
    }
    if (set.max_order > frame.samples_per_segment)
        throw std::string_view("invalid_dts_xll_predictor");
    for (auto& p : predictors)
        if (!p.adaptive) p.fixed = fields.read(2);
    for (auto& p : predictors) read_coefficients(fields, p);
    if (frame.scalable_lsb) {
        if (fields.read(frame.segment_size_bits)) throw std::string_view("unsupported_dts_xll_lsb");
        for (unsigned ch = 0; ch < set.channels; ++ch)
            if (fields.read(8)) throw std::string_view("unsupported_dts_xll_lsb");
    }
    // Table 8-4 permits arbitrary reserved bits before the CRC. The
    // verified height envelope specifically requires only byte alignment.
    if (carrier == Carrier::height) fields.finish("invalid_dts_xll_set_padding");
    return set;
}

// §8.4.2 Figure 8-4. Each entry describes a set within the current
// segment. Each set keeps its own entropy parameters across segments.
Bytes decode_segments(Bytes data, const DtsXllFrame& frame, std::span<const ChannelSet> sets,
                      Carrier carrier) {
    const auto size = (frame.segment_size_bits * frame.segments * sets.size() + 7) / 8 + 2;
    if (size > data.size()) throw std::string_view("short_dts_xll_navi");
    const auto navi = carrier == Carrier::height ? data.first(size) : data.last(size);
    if (!valid_crc(navi)) throw std::string_view("dts_xll_navi_crc");
    Fields index{BitReader(navi.first(size - 2))};
    data = carrier == Carrier::height ? data.subspan(size) : data.first(data.size() - size);
    std::array<Segment, 2> state{};
    for (unsigned i = 0; i < frame.segments; ++i) {
        for (unsigned j = 0; j < sets.size(); ++j) {
            const auto code = index.read(frame.segment_size_bits);
            if (code >= data.size()) throw std::string_view("invalid_dts_xll_segment_size");
            const auto length = static_cast<std::size_t>(code) + 1;
            state[j].decode(data.first(length), sets[j], i * frame.samples_per_segment,
                            frame.samples_per_segment);
            data = data.subspan(length);
        }
    }
    index.finish("invalid_dts_xll_navi_padding");
    for (const auto& set : sets) restore(set);
    return data;
}

} // namespace ooa::dts::xll

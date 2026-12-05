// SPDX-License-Identifier: Apache-2.0
#include "fixtures/iamf_stream.hpp"

#include <fstream>
#include <iostream>

namespace {

using namespace iamf_fixture;
constexpr unsigned frame = 480;
constexpr unsigned units = 4;
constexpr unsigned position_id = 0;
constexpr unsigned gain_id = 30;
constexpr unsigned output_gain_id = 31;
constexpr std::int16_t quiet = -6 * 256;

enum class UnitVariant { regular, masked_padding, bezier_gain };

// Each source channel uses its own exact, integer LPCM sequence.
std::int16_t sample(unsigned channel, unsigned time) {
    return static_cast<std::int16_t>(int((time * (channel * 2 + 5)) % (101 + 6 * channel)) * 151 - 7400);
}

Bytes descriptors() {
    Bytes out;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame));
    append(out, object_element(0, 1, {0}));
    append(out, channel_element(20, 1, {1}, 1, 1));
    append(out, mix_presentation_obu(0, 48000, {{0, gain_id, 0, position_id, {{30, 0, 127}}, 0, {}}},
                                     output_gain_id, {{"en-us", "Moving object"}}));
    append(out, mix_presentation_obu(200, 48000, {{20, 40, 0, {}, {}, 0, {}}}, 41, {{"en-us", "Stereo bed"}}));
    return out;
}

Bytes bezier_gain_block() {
    Bytes payload;
    leb128(payload, gain_id);
    leb128(payload, frame);
    leb128(payload, frame); // Constant subblock duration, one implicit subblock.
    leb128(payload, 2);     // BEZIER mix gain.
    be16(payload, 0);
    be16(payload, static_cast<std::uint16_t>(quiet));
    be16(payload, static_cast<std::uint16_t>(-2 * 256));
    payload.push_back(128); // Control point at 0.5 of the duration, in Q0.8.
    return obu(parameter_block, payload);
}

Bytes temporal_unit(unsigned unit, UnitVariant variant = UnitVariant::regular) {
    Bytes out;
    const Polar left{30, 0, 127}, right{-30, 0, 127};
    if (unit == 2) {
        append(out, polar_block(position_id, {{1, 0, {left}}, {frame - 1, 3, {right}}}));
    } else {
        append(out, polar_block(position_id, {{frame, 0, {unit == 3 ? right : left}}}));
    }
    if (variant == UnitVariant::bezier_gain) {
        append(out, bezier_gain_block());
    } else if (unit == 1) {
        append(out, gain_block(gain_id, {{frame, 1, 0, quiet}}));
    } else {
        const auto gain = unit >= 2 ? quiet : std::int16_t{0};
        append(out, gain_block(gain_id, {{frame, 0, gain, gain}}));
    }
    const auto output_gain = unit == 3 ? quiet : std::int16_t{0};
    append(out, gain_block(output_gain_id, {{frame, 0, output_gain, output_gain}}));

    const unsigned trim_start = unit == 0 ? 17 : 0;
    const unsigned trim_end = unit == units - 1 ? 23 : 0;
    std::vector<std::int16_t> object(frame), bed(2 * frame);
    for (unsigned n = 0; n < frame; ++n) {
        if (variant == UnitVariant::masked_padding && (n < trim_start || n >= frame - trim_end)) continue;
        const auto time = unit * frame + n;
        object[n] = sample(0, time);
        bed[2 * n] = sample(1, time);
        bed[2 * n + 1] = sample(2, time);
    }
    append(out, lpcm_frame(0, object, trim_end, trim_start));
    append(out, lpcm_frame(1, bed, trim_end, trim_start));
    return out;
}

bool write(const char* path, const Bytes& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    return bool(file);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::cerr << "usage: ooa_iamf_c_api_fixture <full.iamf> <seek.iamf> <masked.iamf>\n";
        return 2;
    }
    auto complete = descriptors();
    auto seek = complete;
    auto masked = complete;
    const auto delimiter = obu(temporal_delimiter, {});
    for (unsigned u = 0; u < units; ++u) {
        append(complete, delimiter);
        append(complete, temporal_unit(u));
        append(masked, temporal_unit(u, UnitVariant::masked_padding));
    }
    append(seek, delimiter);
    append(seek, temporal_unit(units - 2, UnitVariant::bezier_gain));
    append(seek, delimiter);
    append(seek, temporal_unit(units - 1));
    if (!write(argv[1], complete) || !write(argv[2], seek) || !write(argv[3], masked)) {
        std::cerr << "could not write authored IAMF fixtures\n";
        return 1;
    }
}

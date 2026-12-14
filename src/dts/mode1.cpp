// SPDX-License-Identifier: Apache-2.0
#include "mode1.hpp"
#include "crc.hpp"
#include "xll.hpp"

#include <algorithm>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using xll::Bytes;

void align(xll::Fields& f) {
    if (f.read((8 - f.bits.position() % 8) % 8)) throw "invalid_dts_mode1_alignment"sv;
}

// The two maps use different column orders and share the same six-bit gains.
// Read the variable-length rows before locating the protected metadata end.
Bytes metadata(Bytes tail, Mode1Result& out) {
    xll::Fields f{BitReader(tail)};
    f.read(28); // Type 241 and profile flags identified by mode1_prefix.
    out.count = f.read(4) + 1;
    if ((out.count != 1 && out.count != 2 && out.count != 4) ||
        f.read(4) != 3 || f.read(5) || f.read(3) != 2 || f.read(12) != 0x84b || f.read(8))
        throw "unsupported_dts_mode1_layout"sv;
    for (unsigned i = 0; i < out.count; ++i) {
        if (f.read(3) != 7 || f.read(3) != i || f.read(2) != 1 || f.read(10))
            throw "unsupported_dts_mode1_source"sv;
    }

    auto points = std::span(out.points).first(out.count);
    for (auto& point : points) {
        // One full-scale point at unit radius, with a single reference row.
        if (f.read(3) || f.read(7) != 32 || f.read(2) != 3 || f.read(2) ||
            f.read(6) != 61 || f.read(6) != 63)
            throw "unsupported_dts_mode1_gain_or_radius"sv;
        point.azimuth = f.read(8);
        point.elevation = f.read(7);
        if (point.azimuth > 239 || point.elevation > 120 || f.read(1) || f.read(2) != 2)
            throw "unsupported_dts_mode1_position"sv;
        const auto mask = f.read(8);
        for (unsigned column = 0; column < point.fold_codes.size(); ++column) {
            if (!(mask & (1u << column))) continue;
            auto& code = point.fold_codes[column];
            code = f.read(6);
            if (!code || code > 61) throw "unsupported_dts_mode1_fold_gain"sv;
        }
    }
    if (f.read(1)) {
        for (auto& point : points) {
            point.auxiliary = f.read(1);
            if (point.auxiliary && (f.read(2) || f.read(5) != 8 || f.read(8) != 128 ||
                                    f.read(2) != 3 || f.read(6) != 61))
                throw "unsupported_dts_mode1_auxiliary"sv;
        }
    }
    align(f);
    // Type 3 announces the four overhead signals. Only the observed 7.1.4
    // mapping has a known inverse, with a unit coefficient on each top.
    if (f.read(8) != 3 || f.read(9) || f.read(4) != 1 || f.read(4) != 1 || f.read(6) ||
        f.read(1) != 1 || f.read(6) != 61 || f.read(1) || f.read(3) != 3 || f.read(16) != 0x886b ||
        f.read(5) != 2 || f.read(6) || f.read(2) != 2 || f.read(12) != 0x3fa)
        throw "unsupported_dts_mode1_height_layout"sv;
    constexpr unsigned pairs[]{0x012, 0x024, 0x440, 0x880};
    for (unsigned i = 0; i < out.height_codes.size(); ++i) {
        if (f.read(12) != pairs[i]) throw "unsupported_dts_mode1_height_map"sv;
        const auto code = f.read(6);
        if ((code != 55 && code != 61) || f.read(6) != 61)
            throw "unsupported_dts_mode1_height_gain"sv;
        out.height_codes[i] = code;
    }
    align(f);
    f.read(16);
    const auto end = f.bits.position() / 8;
    if (!valid_crc(tail.first(end))) throw "dts_mode1_metadata_crc"sv;
    return tail.subspan(end);
}

void padding(Bytes bytes) {
    if (bytes.size() > 3 || std::any_of(bytes.begin(), bytes.end(), [](auto b) { return b != 0; }))
        throw "invalid_dts_mode1_padding"sv;
}

// Each group has an independent common header, set and NAVI. Its declared
// byte count starts at the private sync immediately after the group mask.
Bytes layer(Bytes data, unsigned mask, unsigned channels, Mode1Layer& output) {
    xll::Fields prefix{BitReader(data)};
    if (prefix.read(8) != mask || prefix.read(32) != 0x34388c4f)
        throw "unsupported_dts_mode1_layer"sv;
    data = data.subspan(1);
    prefix.read(4);
    const auto header = prefix.read(8) + 1;
    if (header <= 6 || header > data.size()) throw "invalid_dts_mode1_header_size"sv;
    if (!valid_crc(data.subspan(4, header - 4))) throw "dts_mode1_header_crc"sv;
    xll::Fields fields{BitReader(data.subspan(4, header - 6))};
    DtsXllFrame frame;
    xll::read_common(fields, frame);
    if (frame.version != 1 || frame.channel_sets != 1 || frame.samples_per_segment < 2 ||
        frame.samples_per_segment > 256 || frame.samples_per_segment * frame.segments != 512 ||
        frame.fixed_lsb_width || frame.band_crc)
        throw "unsupported_dts_mode1_layer_geometry"sv;
    fields.finish("invalid_dts_mode1_header_padding");
    if (frame.byte_count < header || frame.byte_count > data.size() || frame.byte_count % 4)
        throw "invalid_dts_mode1_layer_size"sv;

    const auto size = static_cast<std::size_t>(frame.byte_count);
    auto coded = data.subspan(header, size - header);
    auto set = xll::read_set(coded, frame, 48000, xll::Carrier::mode1);
    if (set.channels != channels || set.storage_bits != 24 || set.lsb_bytes)
        throw "unsupported_dts_mode1_waveforms"sv;
    output.bits = set.bits;
    output.segments = frame.segments;
    for (unsigned i = 0; i < channels; ++i) {
        if (set.split[i].shift) throw "unsupported_dts_mode1_low_bits"sv;
        set.pcm[i] = output.pcm[i];
    }
    padding(xll::decode_segments(coded, frame, {&set, 1}, xll::Carrier::mode1));
    if (set.bits < 24)
        for (auto samples : std::span(set.pcm).first(channels))
            for (auto& s : samples) s *= 1 << (24 - set.bits);
    return data.subspan(size);
}
} // namespace

Mode1Result decode_mode1(const DtsXllFrame& frame, xll::Bytes exss) noexcept try {
    if (!mode1_prefix(frame) || frame.channel_sets != 2 ||
        std::uint64_t{frame.samples_per_segment} * frame.segments != 512)
        return {"unsupported_dts_mode1_frame"};
    if (frame.aligned_tail_offset > exss.size() ||
        frame.aligned_tail_bytes > exss.size() - frame.aligned_tail_offset || frame.aligned_tail_bytes % 4)
        return {"invalid_dts_mode1_size"};

    Mode1Result result;
    auto data = metadata(exss.subspan(frame.aligned_tail_offset, frame.aligned_tail_bytes), result);
    data = layer(data, 3, result.count, result.objects);
    padding(layer(data, 2, 4, result.heights));
    return result;
} catch (std::string_view error) {
    return {error};
}

} // namespace ooa::dts

// SPDX-License-Identifier: Apache-2.0
#include "hd_objects.hpp"
#include "hd_fold.hpp"
#include "spatial_codes.hpp"
#include "crc.hpp"
#include "xll.hpp"

#include <algorithm>

namespace ooa::dts {
namespace {
using namespace std::string_view_literals;
using xll::Bytes;

void align(xll::Fields& f) {
    if (f.read((8 - f.bits.position() % 8) % 8)) throw "invalid_dts_hd_object_alignment"sv;
}

// Type 241 selects a reference layout and declares the object indices
// before giving their positions. The short D1 has no explicit mix rows.
void declarations(xll::Fields& f, HdObjects& out) {
    f.read(28); // Type and profile flags checked by hd_object_prefix.
    out.count = f.read(4) + 1;
    if (f.read(4) != 3 || f.read(5)) throw "unsupported_dts_hd_object_layout"sv;
    const auto width = 4 * (1 + f.read(3));
    const auto mask = f.read(width);
    if (width == 4 && mask == 0xf && out.count == 1)
        out.bed_channels = 6;
    else if (width == 12 && mask == 0x84b && (out.count == 1 || out.count == 2 || out.count == 4))
        out.bed_channels = 8;
    else throw "unsupported_dts_hd_reference_layout"sv;
    if (f.read(8)) throw "unsupported_dts_hd_reference_flags"sv;

    for (unsigned i = 0; i < out.count; ++i) {
        if (!f.read(1) || f.read(2) != (out.has_heights() ? 3u : 1u) || f.read(3) != i)
            throw "unsupported_dts_hd_object_index"sv;
        const auto mode = f.read(2);
        if (mode > 1 || (mode == 0 && out.count != 2) ||
            (i && (mode == 0) != out.positional) || f.read(10))
            throw "unsupported_dts_hd_object_mode"sv;
        out.positional = mode == 0;
    }
}

void point_data(xll::Fields& f, HdPoint& point, const HdObjects& out) {
    const auto flags = f.read(out.positional ? 4 : 3);
    const auto options = f.read(7);
    if (flags != unsigned(out.positional) || (options != 32 && !(out.positional && options == 36)) ||
        f.read(2) != 3 || f.read(2) || f.read(6) != 61 || f.read(6) != 63)
        throw "unsupported_dts_hd_point_parameters"sv;
    point.azimuth = f.read(8);
    point.elevation = f.read(7);
    if (point.azimuth > 239 || point.elevation > 120 || f.read(1))
        throw "unsupported_dts_hd_point_position"sv;
    point.direct = options == 36;
    if (out.positional) {
        point.gains = position_fold(azimuth_degrees(point.azimuth), elevation_degrees(point.elevation),
                                    point.direct);
        return;
    }

    if (f.read(2) != 2) throw "unsupported_dts_hd_reference_rows"sv;
    const auto mask = f.read(out.bed_channels);
    for (unsigned column = 0; column < out.bed_channels; ++column) {
        if (!(mask & (1u << column))) continue;
        const auto code = f.read(6);
        if (!code || code > 61) throw "unsupported_dts_mode1_fold_gain"sv;
        point.fold_codes[column] = code;
        point.gains[column] = gain_q15(code - 1) / 32768.;
    }
}

void height_map(xll::Fields& f, HdObjects& out) {
    // Type 3 announces the four overhead signals. Only the observed 7.1.4
    // mapping has a known inverse, with a unit coefficient on each top.
    if (f.read(8) != 3 || f.read(9) || f.read(4) != 1 || f.read(4) != 1 || f.read(6) ||
        f.read(1) != 1 || f.read(6) != 61 || f.read(1) || f.read(3) != 3 || f.read(16) != 0x886b ||
        f.read(5) != 2 || f.read(6) || f.read(2) != 2 || f.read(12) != 0x3fa)
        throw "unsupported_dts_hd_height_layout"sv;
    constexpr unsigned pairs[]{0x012, 0x024, 0x440, 0x880};
    for (unsigned i = 0; i < out.height_codes.size(); ++i) {
        if (f.read(12) != pairs[i]) throw "unsupported_dts_hd_height_map"sv;
        const auto code = f.read(6);
        if ((code != 55 && code != 61) || f.read(6) != 61)
            throw "unsupported_dts_hd_height_gain"sv;
        out.height_codes[i] = code;
    }
}

Bytes metadata(Bytes tail, HdObjects& out) {
    xll::Fields f{BitReader(tail)};
    declarations(f, out);
    auto points = std::span(out.points).first(out.count);
    for (auto& point : points) point_data(f, point, out);
    if (f.read(1)) {
        if (!out.mode1_v1()) throw "unsupported_dts_hd_object_auxiliary"sv;
        for (auto& point : points) {
            point.auxiliary = f.read(1);
            if (point.auxiliary && (f.read(2) || f.read(5) != 8 || f.read(8) != 128 ||
                                    f.read(2) != 3 || f.read(6) != 61))
                throw "unsupported_dts_mode1_auxiliary"sv;
        }
    }
    align(f);
    if (out.has_heights()) {
        height_map(f, out);
        align(f);
    }
    f.read(16);
    const auto end = f.bits.position() / 8;
    if (!valid_crc(tail.first(end))) throw "dts_hd_object_metadata_crc"sv;
    return tail.subspan(end);
}

void padding(Bytes bytes) {
    if (bytes.size() > 3 || std::any_of(bytes.begin(), bytes.end(), [](auto b) { return b != 0; }))
        throw "invalid_dts_hd_object_padding"sv;
}

// Each group has an independent common header, set and NAVI. Its declared
// byte count starts at the private sync immediately after the group mask.
Bytes layer(Bytes data, unsigned mask, unsigned channels, HdLayer& output) {
    xll::Fields prefix{BitReader(data)};
    if (prefix.read(8) != mask || prefix.read(32) != 0x34388c4f)
        throw "unsupported_dts_hd_object_layer"sv;
    data = data.subspan(1);
    prefix.read(4);
    const auto header = prefix.read(8) + 1;
    if (header <= 6 || header > data.size()) throw "invalid_dts_hd_object_header_size"sv;
    if (!valid_crc(data.subspan(4, header - 4))) throw "dts_hd_object_header_crc"sv;
    xll::Fields fields{BitReader(data.subspan(4, header - 6))};
    DtsXllFrame frame;
    xll::read_common(fields, frame);
    if (frame.version != 1 || frame.channel_sets != 1 || frame.samples_per_segment < 2 ||
        frame.samples_per_segment > 256 || frame.samples_per_segment * frame.segments != 512 ||
        frame.fixed_lsb_width || frame.band_crc)
        throw "unsupported_dts_hd_object_layer_geometry"sv;
    fields.finish("invalid_dts_hd_object_header_padding");
    if (frame.byte_count < header || frame.byte_count > data.size() || frame.byte_count % 4)
        throw "invalid_dts_hd_object_layer_size"sv;

    const auto size = static_cast<std::size_t>(frame.byte_count);
    auto coded = data.subspan(header, size - header);
    auto set = xll::read_set(coded, frame, 48000, xll::Carrier::hd_objects);
    if (set.channels != channels || set.storage_bits != 24 || set.lsb_bytes)
        throw "unsupported_dts_hd_object_waveforms"sv;
    output.bits = set.bits;
    output.segments = frame.segments;
    for (unsigned i = 0; i < channels; ++i) {
        if (set.split[i].shift) throw "unsupported_dts_hd_object_low_bits"sv;
        set.pcm[i] = output.pcm[i];
    }
    padding(xll::decode_segments(coded, frame, {&set, 1}, xll::Carrier::hd_objects));
    if (set.bits < 24)
        for (auto samples : std::span(set.pcm).first(channels))
            for (auto& s : samples) s *= 1 << (24 - set.bits);
    return data.subspan(size);
}
} // namespace

HdObjects decode_hd_objects(const DtsXllFrame& frame, xll::Bytes exss) noexcept try {
    if (!hd_object_prefix(frame) ||
        std::uint64_t{frame.samples_per_segment} * frame.segments != 512)
        return {"unsupported_dts_hd_object_frame"};
    if (frame.aligned_tail_offset > exss.size() ||
        frame.aligned_tail_bytes > exss.size() - frame.aligned_tail_offset || frame.aligned_tail_bytes % 4)
        return {"invalid_dts_hd_object_size"};

    HdObjects result;
    auto data = metadata(exss.subspan(frame.aligned_tail_offset, frame.aligned_tail_bytes), result);
    try {
        if (frame.channel_sets != (result.has_heights() ? 2u : 1u))
            throw "unsupported_dts_hd_reference_sets"sv;
        data = layer(data, result.has_heights() ? 3 : 1, result.count, result.objects);
        if (result.has_heights()) data = layer(data, 2, 4, result.heights);
        padding(data);
    } catch (std::string_view error) {
        // Inspection can retain the CRC-verified carrier identity, but no
        // partially decoded signals or object bindings.
        return {.error = error, .bed_channels = result.bed_channels, .positional = result.positional};
    }
    return result;
} catch (std::string_view error) {
    return {error};
}

} // namespace ooa::dts

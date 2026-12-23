// SPDX-License-Identifier: Apache-2.0
#include "native_auto.hpp"

namespace ooa::dts {
using namespace std::string_view_literals;

namespace channel {
using Output = CoreDecoder::Output;

Source source(const DtsAccessUnitResult& unit) {
    using enum DtsHdComponentKind;
    const auto mask = unit.asset().component_mask;
    if (unit.has_hd() && !unit.asset().one_to_one) {
        if (!unit.asset().representation_type && mask == static_cast<unsigned>(core)) return Source::matrix_input;
        throw "unsupported_dts_channel_representation"sv;
    }
    const bool has_core = unit.has_hd() ? (mask & (0x001u | static_cast<unsigned>(core))) != 0
                                        : unit.has_core();
    if (mask & static_cast<unsigned>(xll)) return has_core ? Source::ma : Source::xll;
    if (mask == static_cast<unsigned>(lbr)) return Source::express;
    if (!has_core) throw "unsupported_dts_channel_source"sv;
    if (mask & (static_cast<unsigned>(xxch) | static_cast<unsigned>(x96) | static_cast<unsigned>(xbr)))
        return Source::hra;
    // A separate Core can be selected directly by the directory. Neither
    // auxiliary payloads nor other component masks are plain Core assets.
    if (unit.has_hd() && mask != static_cast<unsigned>(core) && !matches_components(unit, 0))
        throw "unsupported_dts_channel_components"sv;
    if (!unit.core.extension_present) return Source::core;
    if (unit.core.extension_id == 0) return Source::es;
    if (unit.core.extension_id == 2) return Source::x96;
    if (unit.core.extension_id == 6) return Source::hra;
    throw "unsupported_dts_core_extension"sv;
}

Decoder make_decoder(Source kind) {
    switch (kind) {
    case Source::core: return CoreDecoder{Output::core};
    case Source::matrix_input: return CoreDecoder{Output::matrix_input};
    case Source::es: return CoreDecoder{Output::es};
    case Source::ma: return CoreDecoder{Output::xll};
    case Source::xll: return XllBedDecoder{};
#ifdef OOA_HAVE_DTS_HRA
    case Source::hra: return CoreDecoder{Output::hra};
#endif
#ifdef OOA_HAVE_DTS_X96
    case Source::x96: return CoreDecoder{Output::x96};
#endif
#ifdef OOA_HAVE_DTS_LBR
    case Source::express: return LbrDecoder{};
#endif
    default: throw "unsupported_dts_channel_decoder"sv;
    }
}

} // namespace channel

DtsPcmResult NativeAutoDecoder::decode(std::span<const std::uint8_t> packet, bool preroll) try {
    auto unit = selection_.read(packet);
    if (unit.status != DtsProbeStatus::frame_ready || unit.consumed_bytes != packet.size())
        return {.error = unit.error.empty() ? "expected one DTS access unit" : unit.error,
                .failure = DtsDecodeFailure::framing,
                .error_offset = unit.status == DtsProbeStatus::frame_ready ? unit.consumed_bytes : unit.byte_offset};
    if (const auto error = selection_.apply(unit, packet); !error.empty()) return packet_failure(error);

    // A Core-only decoder also accepts richer AUs when explicitly requested.
    // Re-evaluate every directory before advancing its prediction state.
    const auto kind = channel::source(unit);
    if (kind == channel::Source::matrix_input) return packet_failure("unsupported_dts_matrix_requires_mix");
    if (decoder_ && kind != source_) return packet_failure("unsupported_dts_channel_codec_change");
    if (!decoder_) {
        decoder_.emplace(channel::make_decoder(kind));
        source_ = kind;
    }
    return std::visit([&](auto& decoder) {
        if constexpr (std::is_same_v<std::decay_t<decltype(decoder)>, CoreDecoder>)
            return decoder.decode_selected(unit, packet, preroll);
        else return decoder.decode_asset(unit, packet, preroll);
    }, *decoder_);
} catch (std::string_view error) {
    return packet_failure(error);
}

const char* NativeAutoDecoder::backend_profile() const noexcept {
    using enum channel::Source;
    if (!decoder_) return nullptr;
    switch (source_) {
    case core: return "native_core";
    case es: return "native_es";
    case x96: return "native_96_24";
    case hra: return "native_hra";
    case ma: return "native_xll_core";
    case xll: return "native_xll_bed";
    case express: return "native_express";
    default: return nullptr;
    }
}

} // namespace ooa::dts

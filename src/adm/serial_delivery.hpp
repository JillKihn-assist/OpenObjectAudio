// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "source.hpp"

#include <ooa/adm_serial.hpp>
#include <span>

namespace ooa::adm_detail {
class CompiledTimeline;
struct SerialDelivery {
    // BW64 owns the sample clock and word format. read() still takes normalised floats.
    static std::unique_ptr<AdmSerialReader> for_file(AdmSerialOptions options, PcmFormat format,
                                                     std::span<const ChnaEntry> chna,
                                                     std::vector<std::string> complementary, bool matrix_fir = false);
    // Feed the first snapshot to a fresh file reader; static chunks return
    // nullopt. The catalogue requires no selected programme or PCM delivery.
    static std::optional<AdmCatalogue> catalogue(AdmSerialReader& reader, std::string_view xml);
    static bool transports(AdmSerialReader& reader, std::string_view xml, std::vector<AdmTransportInfo>& result);
    // File position of the XML supplying the current diagnostic. A divided
    // frame's effective mapping may have arrived in an earlier chunk.
    static std::uint64_t& xml_origin(AdmSerialReader& reader) noexcept;
    static const CompiledTimeline& timeline(const AdmSerialReader& reader) noexcept;
    // Known restart point that preserves this frame and its successors.
    enum class Replay { keep, here, previous_full };
    static Replay replay(const AdmSerialReader& reader) noexcept;
    // Replaying metadata for a seek can skip up to remaining() PCM frames.
    static void skip(AdmSerialReader& reader, std::uint32_t frames) noexcept;
    // A host that cannot allocate its views can retry the undelivered PCM
    // with a different block size. Reading PCM only advances the sample cursor.
    static void undo(AdmSerialReader& reader, const SceneFrame& frame) noexcept;
    static void undo(AdmReader& reader, const SceneFrame& frame,
                     std::shared_ptr<const AdmMetadata> previous) noexcept;
};
} // namespace ooa::adm_detail

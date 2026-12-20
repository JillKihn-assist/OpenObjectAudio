// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include "dts_ace.hpp"
#include "../dts/ace_layout.hpp"

namespace host {
using namespace ooa;

AceStream::AceStream(const ooa_dts_ace_options& config)
    : options(config), decoder(config.prediction == OOA_DTS_ACE_UNARY21
        ? dts::ace::Prediction::unary21 : dts::ace::Prediction::uniform11) {
    for (unsigned i = 0; i < options.source_count; ++i)
        roles[i] = static_cast<SpeakerRole>(options.source_roles[i]);
}

void AceStream::bind(const dts::ace::Packet& packet) {
    const auto& layout = packet.layout;
    auto order = dts::ace::channel_order(packet, source());
    source_for_output = std::move(order.source_for_output);
    info.prediction = options.prediction;
    info.lookahead_samples = std::tuple_size_v<dts::ace::Plane>;
    info.channel_count = static_cast<uint32_t>(layout.size());
    info.binding = source().empty() ? OOA_DTS_ACE_UNIQUE : OOA_DTS_ACE_EXTERNAL;
    for (unsigned i = 0; i < layout.size(); ++i) {
        info.declared[i] = speaker(layout[i]);
        if (const auto role = order.coded_roles[i]) {
            info.coded_known_mask |= 1u << i;
            info.coded_roles[i] = static_cast<uint32_t>(*role);
        } else {
            info.binding = OOA_DTS_ACE_PARTIAL;
        }
    }
    if (info.binding == OOA_DTS_ACE_EXTERNAL) output_layout = layout;
    if (info.binding == OOA_DTS_ACE_UNIQUE) {
        for (auto role : order.coded_roles)
            output_layout.push_back(*std::ranges::find(layout, *role, &Speaker::role));
    }
}

void AceStream::remember(const DtsUhdFrame& header) {
    pending_bytes = static_cast<uint32_t>(header.frame_bytes);
    pending_gain = decoder.format().object_gain;
    pending_static = decoder.format().static_metadata;
    info.sync_frame = header.sync_frame;
    const auto& stats = decoder.allocation_stats();
    for (unsigned i = 0; i < stats.models.size(); ++i)
        info.allocation_models[i] = static_cast<uint32_t>(stats.models[i]);
    info.streams_with_spare_bytes = static_cast<uint32_t>(stats.streams_with_spare_bytes);
    info.nonzero_spare_streams = static_cast<uint32_t>(stats.nonzero_spare_streams);
    info.max_spare_bits = stats.max_spare_bits;
    info.over_budget_streams = static_cast<uint32_t>(stats.over_budget_streams);
    info.max_deficit_bits = static_cast<uint32_t>(stats.max_deficit_bits);
}

SceneFrameResult AceStream::scene(std::span<const dts::ace::Plane> pcm, uint64_t epoch, int64_t sample) const {
    SceneFrameData data;
    data.info = {epoch, decoder.format().rate, sample, info.lookahead_samples, {}};
    data.planes.reserve(pcm.size());
    DirectSpeakers bed;
    bed.layout = output_layout;
    for (std::size_t c = 0; c < pcm.size(); ++c) {
        const auto& plane = pcm[source_for_output.empty() ? c : source_for_output[c]];
        const auto id = SignalId{bed.layout.empty() ? c + 1 : uint64_t(bed.layout[c].role) + 1};
        data.planes.push_back({id, {plane.begin(), plane.end()}});
        if (!bed.layout.empty()) bed.signals.push_back(id);
    }
    if (!bed.layout.empty()) data.elements.push_back({ElementId{1}, std::move(bed)});
    // The sole full-mix object feeds every output. Keep its source
    // planes unscaled and apply its gain before playback processing.
    if (pending_gain != 1.0) return SceneFrame::create(data, {}, {{UINT32_MAX, pending_gain}});
    return SceneFrame::create(data);
}
} // namespace host

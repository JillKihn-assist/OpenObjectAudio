// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "layout.hpp"
#include <ooa/scene_frame.hpp>
#include <ooa/joc_scene_binding.hpp>
#include <atomic>

struct HostElement {
    ooa_element_view view{};
    std::vector<uint64_t> signals;
    std::vector<ooa_speaker> speakers;
};
struct HostUpdate {
    ooa_update_view view{};
    ooa_oamd_state native{}, effective{};
};
struct HostControl {
    ooa_control_view view{};
    std::vector<ooa_trim_config> trims;
    std::vector<uint8_t> disable;
};
struct HostSource {
    std::shared_ptr<const ooa::OamdFrame> native;
    const ooa::JocBindingMetadata* binding{};
    ooa::JocBindingOrigin origin;
    std::optional<int64_t> applies_at, coverage_end;
};
struct ooa_frame {
    mutable std::atomic<size_t> refs{1};
    ooa_frame_info info{};
    std::shared_ptr<const ooa::SceneFrame> scene;
    std::shared_ptr<const ooa::JocBoundFrame> bound;
    std::vector<ooa_signal_view> signals;
    std::vector<HostElement> elements;
    std::vector<HostUpdate> updates;
    std::vector<ooa_blob_view> blobs;
    std::vector<HostSource> sources;
    std::vector<HostControl> controls;
    std::vector<ooa_gain_view> gains;
};

namespace host {
template <class T> ooa_array array(const std::vector<T>& v) {
    return {v.data(), static_cast<uint32_t>(v.size()), sizeof(T)};
}
template <class T, class F> ooa_status each(ooa_array a, uint32_t minimum, F consume) {
    if (a.count &&
        (!a.data || a.stride < minimum || a.count > std::numeric_limits<ptrdiff_t>::max() / a.stride))
        return OOA_INVALID_ARGUMENT;
    auto base = static_cast<const unsigned char*>(a.data);
    for (uint32_t i = 0; i < a.count; ++i) {
        auto ptr = base + size_t(i) * a.stride;
        uint32_t sz;
        std::memcpy(&sz, ptr, sizeof(sz));
        if (sz > a.stride)
            return OOA_INVALID_ARGUMENT;
        T value{};
        auto st = input(reinterpret_cast<const T*>(ptr), value, minimum);
        if (st != OOA_OK || (st = consume(value)) != OOA_OK)
            return st;
    }
    return OOA_OK;
}
ooa_speaker speaker(const ooa::Speaker& s);
ooa_status speakers(ooa_array input, ooa::SpeakerLayout& result);
void build_views(ooa_frame&);
ooa_slot slot_identity(const ooa::OamdSlot&);
void inspect_source(ooa_frame&, const std::shared_ptr<const ooa::OamdFrame>&, const ooa::JocBindingOrigin&);
void fill_info(ooa_frame_info&, const ooa::FrameInfo&);
ooa_status OOA_CALL query_capability(const ooa_capability_query*, ooa_capability_info*) noexcept;
ooa_status OOA_CALL decoder_create(const ooa_decoder_config*, ooa_decoder**) noexcept;
void OOA_CALL decoder_destroy(ooa_decoder*) noexcept;
ooa_status OOA_CALL decoder_push(ooa_decoder*, const ooa_input*, uint64_t*) noexcept;
ooa_status OOA_CALL decoder_receive(ooa_decoder*, ooa_frame**) noexcept;
ooa_status OOA_CALL decoder_finish(ooa_decoder*) noexcept;
ooa_status OOA_CALL decoder_reset(ooa_decoder*, uint64_t) noexcept;
ooa_status OOA_CALL decoder_pending_config(const ooa_decoder*, ooa_stream_config*) noexcept;
ooa_status OOA_CALL decoder_accept_config(ooa_decoder*, uint64_t, uint64_t) noexcept;
ooa_status OOA_CALL decoder_diagnostic(const ooa_decoder*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL frame_create(const ooa_frame_desc*, ooa_frame**) noexcept;
void OOA_CALL frame_retain(const ooa_frame*) noexcept;
void OOA_CALL frame_release(const ooa_frame*) noexcept;
ooa_status OOA_CALL frame_info(const ooa_frame*, ooa_frame_info*) noexcept;
ooa_status OOA_CALL frame_signal(const ooa_frame*, uint32_t, ooa_signal_view*) noexcept;
ooa_status OOA_CALL frame_element(const ooa_frame*, uint32_t, ooa_element_view*) noexcept;
ooa_status OOA_CALL frame_update(const ooa_frame*, uint32_t, ooa_update_view*) noexcept;
ooa_status OOA_CALL frame_blob(const ooa_frame*, uint32_t, ooa_blob_view*) noexcept;
ooa_status OOA_CALL renderer_create(const ooa_render_config*, ooa_renderer**) noexcept;
void OOA_CALL renderer_destroy(ooa_renderer*) noexcept;
ooa_status OOA_CALL renderer_process(ooa_renderer*, const ooa_frame*, const ooa_audio_buffer*,
                                     ooa_render_result*) noexcept;
ooa_status OOA_CALL renderer_drain(ooa_renderer*, ooa_render_result*) noexcept;
ooa_status OOA_CALL renderer_reset(ooa_renderer*, uint64_t) noexcept;
ooa_status OOA_CALL renderer_diagnostic(const ooa_renderer*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL frame_source(const ooa_frame*, uint32_t, ooa_source_view*) noexcept;
ooa_status OOA_CALL frame_issue(const ooa_frame*, uint32_t source, uint32_t index, ooa_issue_view*) noexcept;
ooa_status OOA_CALL frame_control(const ooa_frame*, uint32_t, ooa_control_view*) noexcept;
ooa_status OOA_CALL frame_gain(const ooa_frame*, uint32_t, ooa_gain_view*) noexcept;
ooa_status OOA_CALL renderer_speaker(const ooa_renderer*, uint32_t, ooa_speaker_view*) noexcept;
ooa_status OOA_CALL access_unit_probe(const ooa_probe_input*, ooa_access_unit_info*) noexcept;
} // namespace host

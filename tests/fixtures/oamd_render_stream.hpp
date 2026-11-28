// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/joc_scene_binding.hpp>
#include OOA_TEST_ETSI_HEADER

#include <algorithm>
#include <cmath>
#include <functional>
#include <stdexcept>

namespace ooa::test {
struct Stream {
    using Role = SpeakerRole;
    JocSignalDecoder signal{ooa::etsi_ts103420::prot64};
    JocSceneBinding binding;
    void submit(const OamdFrame& native, std::int64_t start = 0, unsigned seq = 0, unsigned offset = 0,
                std::optional<unsigned> duration = {}, JocSignalStatus expected = JocSignalStatus::ok,
                std::optional<std::size_t> impulse_slot = {},
                const std::function<float(Role, unsigned)>& stimulus = {}) {
        JocBindingOrigin owner;
        owner.owner = {7, 48000, start, 1536, {}};
        owner.oamd_config.sample_offset = offset;
        owner.oamd_config.duration = duration;
        if (binding.submit(owner, native) != JocBindingStatus::ok) throw std::runtime_error("OAMD submission failed");
        SceneFrameData base;
        base.info = owner.owner;
        JocDecodedFrame joc;
        joc.channels = 5;
        joc.sequence_count = seq;
        joc.clip_gain_x = 4;
        joc.clip_gain = 1;
        unsigned rows{};
        bool lfe{}, impulse_lfe{};
        std::optional<unsigned> impulse_row;
        for (std::size_t i = 0; i < native.program.slots.size(); ++i) {
            const auto& slot = native.program.slots[i];
            const auto* bed = std::get_if<OamdBedSlot>(&slot);
            if (bed && bed->speaker == OamdSpeaker::lfe) {
                lfe = true;
                impulse_lfe = i == impulse_slot;
            } else {
                if (i == impulse_slot) impulse_row = rows;
                ++rows;
            }
        }
        std::vector<Role> roles{Role::front_left, Role::front_right, Role::centre, Role::surround_left,
                                Role::surround_right};
        if (lfe) roles.push_back(Role::lfe);
        DirectSpeakers bed;
        for (std::size_t ch = 0; ch < roles.size(); ++ch) {
            const SignalId id{100 - ch};
            bed.signals.push_back(id);
            bed.layout.push_back({roles[ch], {}, 0});
            std::vector<float> data(1536);
            if (impulse_slot) {
                if (roles[ch] == (impulse_lfe ? Role::lfe : Role::front_left)) {
                    data[211] = .75f;
                    data[333] = -.5f;
                }
            } else if (stimulus) {
                for (unsigned i = 0; i < data.size(); ++i) data[i] = stimulus(roles[ch], i);
            } else {
                for (unsigned i = 0; i < data.size(); ++i)
                    data[i] = static_cast<float>(.23 * std::sin((i + 17) * (ch + 1) * .053));
            }
            base.planes.push_back({id, std::move(data)});
        }
        base.elements.push_back({ElementId{19}, std::move(bed)});
        std::ranges::reverse(base.planes);
        for (unsigned i = 0; i < rows; ++i) {
            auto& row = joc.objects.emplace_back();
            row.side_info_present = true;
            row.band_count = row.data_points = 1;
            row.quantization_steps = 96;
            row.coefficients.assign(5, 48);
            if (!impulse_slot) row.coefficients[i % 5] = 53 + i / 5;
            else if (i == impulse_row) row.coefficients[0] = 53;
        }
        const auto frame = SceneFrame::create(base);
        if (!frame) throw std::runtime_error("base scene creation failed");
        if (signal.submit(joc, *frame.frame) != expected) throw std::runtime_error("unexpected JOC submission status");
    }
    std::shared_ptr<const JocBoundFrame> take(unsigned count) {
        const auto raw = signal.receive(count);
        if (raw.status != JocSignalStatus::ok) throw std::runtime_error("JOC receive failed");
        auto r = binding.bind(raw.block);
        if (r.status != JocBindingStatus::ok) throw std::runtime_error("JOC binding failed");
        return r.frame;
    }
};
} // namespace ooa::test

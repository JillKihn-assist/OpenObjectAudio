// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "wave.hpp"
#include <ooa/ooa.h>

namespace cli {
class RenderBuffer {
  public:
    // Plane views stay valid until the next render, including a drain with audio.
    std::span<const Plane> planes() const { return planes_; }

    template <class Check>
    ooa_render_result render(const ooa_api_v1 &api, ooa_renderer *renderer, const ooa_frame *frame,
                             uint32_t channels, uint32_t count, Check check) {
        rendered_.resize(channels);
        outputs_.resize(channels);
        planes_.resize(channels);
        for (uint32_t i = 0; i < channels; ++i) {
            rendered_[i].resize(count);
            outputs_[i] = rendered_[i].data();
            planes_[i] = {outputs_[i], 1};
        }
        ooa_audio_buffer buffer{};
        buffer.struct_size = sizeof(buffer);
        buffer.channel_count = channels;
        buffer.planes = outputs_.data();
        buffer.frame_capacity = count;
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        const auto status = frame ? api.renderer_process(renderer, frame, &buffer, &result)
                                  : api.renderer_drain_audio(renderer, &buffer, &result);
        if (status != OOA_OK) check(status, frame ? "renderer_process" : "renderer_drain_audio");
        return result;
    }

    template <class Check, class Write>
    void drain(const ooa_api_v1 &api, ooa_renderer *renderer, uint32_t channels, Check check, Write write) {
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        auto status = api.renderer_drain(renderer, &result);
        if (status == OOA_NEED_OUTPUT) {
            write(render(api, renderer, nullptr, channels, result.required_frames, check));
            status = api.renderer_drain(renderer, &result);
        }
        if (status != OOA_END) check(status, "renderer_drain");
    }

  private:
    std::vector<std::vector<float>> rendered_;
    std::vector<float *> outputs_;
    std::vector<Plane> planes_;
};

} // namespace cli

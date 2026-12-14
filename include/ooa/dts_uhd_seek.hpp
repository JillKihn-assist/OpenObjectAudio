// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ooa {

// One selectable UHD presentation. The configuration owns its ID list.
// An older library rejects the selection flag instead of playing defaults.
inline ooa_dts_config dts_uhd_config(std::span<const std::uint8_t> object_ids = {}) {
    ooa_dts_config input{};
    input.struct_size = sizeof(input);
    input.presentation = OOA_DTS_UHD_OBJECTS;
    input.input_mode = OOA_ACCESS_UNIT;
    if (!object_ids.empty()) {
        if (object_ids.size() > OOA_DTS_MAX_OBJECT_IDS)
            throw std::invalid_argument("too many DTS-UHD object IDs");
        input.required_flags = OOA_DTS_SELECT_OBJECTS;
        input.object_count = static_cast<std::uint32_t>(object_ids.size());
        std::copy(object_ids.begin(), object_ids.end(), input.object_ids);
    }
    return input;
}

// Worker-side adapter over ABI 1.10. Index complete, immutable access units
// in decode order. Offsets are in the caller's byte source, so interleaved
// MP4 tracks need neither a second file nor a copy of the elementary stream.
// All sample indices here precede movie edits. Use serial calls.
class DtsUhdSeekIndex {
    using Reader = std::unique_ptr<ooa_dts_reader, decltype(ooa_api_v1::dts_destroy)>;
    using Renderer = std::unique_ptr<ooa_renderer, decltype(ooa_api_v1::renderer_destroy)>;
    struct Worker {
        Reader reader{nullptr, nullptr};
        Renderer renderer{nullptr, nullptr};
    };
    struct Packet { std::uint64_t offset; std::uint32_t size; };
    struct Point {
        std::uint64_t frame;
        std::size_t packet;
        Worker worker;
    };
    struct Scratch {
        std::vector<float> pcm;
        std::vector<float*> planes;
        std::vector<std::uint32_t> strides;

        ooa_audio_buffer prepare(std::uint32_t frames, std::uint32_t channels) {
            pcm.resize(std::size_t(frames) * channels);
            planes.resize(channels);
            strides.assign(channels, channels);
            for (std::uint32_t c = 0; c < channels; ++c) planes[c] = pcm.data() + c;
            return {sizeof(ooa_audio_buffer), channels, frames, planes.data(), strides.data()};
        }
    };

public:
    struct Cost { std::uint64_t preroll_frames, bytes_read; };
    struct PacketInfo { std::uint32_t sample_count, signal_count; };

    explicit DtsUhdSeekIndex(ooa_render_config config, std::uint64_t interval = 24000,
                             std::size_t max_checkpoints = 128, std::span<const std::uint8_t> object_ids = {})
        : interval_(interval), limit_(max_checkpoints), rate_(config.sample_rate) {
        if (!interval || !max_checkpoints || config.profile != OOA_SCENE_PROFILE)
            throw std::invalid_argument("expected a scene target and positive checkpoint settings");
        check(ooa_get_api(1, 10, sizeof(api_), &api_));
        auto input = dts_uhd_config(object_ids);
        input.epoch = config.epoch;
        ooa_dts_reader* reader{};
        check(api_.dts_create(&input, &reader));
        live_.reader = Reader(reader, api_.dts_destroy);
        config.required_flags |= OOA_SCENE_CLONEABLE;
        ooa_renderer* renderer{};
        check(api_.renderer_create(&config, &renderer));
        live_.renderer = Renderer(renderer, api_.renderer_destroy);
        if (config.layout == OOA_BINAURAL) channels_ = 2;
        else {
            for (;;) {
                ooa_speaker_view view{};
                view.struct_size = sizeof(view);
                const auto status = api_.renderer_speaker(renderer, channels_, &view);
                if (status == OOA_INVALID_ARGUMENT) break;
                check(status);
                speakers_.push_back(view.speaker);
                ++channels_;
            }
        }
        points_.push_back({0, 0, clone(live_, config.epoch)});
    }

    // The visitor borrows (result, interleaved block, first, count).
    // Sequential delivery includes the leading delay and full filter tail.
    // A decoder or renderer error ends the build, not a read of its valid prefix.
    template<class Visit>
    PacketInfo append(std::uint64_t offset, std::span<const std::uint8_t> packet, Visit&& visit) {
        require_live();
        if (packet.empty() || packet.size() > UINT32_MAX || offset > UINT64_MAX - packet.size())
            throw std::invalid_argument("invalid DTS-UHD access unit extent");
        if (limit_ > 1 && frames_ - points_.back().frame >= interval_) save();
        PacketInfo info{};
        ooa_render_result result{};
        try {
            result = process(live_, offset, packet, scratch_, info);
            packets_.push_back({offset, static_cast<std::uint32_t>(packet.size())});
        } catch (...) {
            live_ = {};
            throw;
        }
        frames_ += info.sample_count;
        delay_ = result.delay_samples;
        visit(std::as_const(result), std::span<const float>(scratch_.pcm), 0u, result.output_frames);
        return info;
    }

    PacketInfo append(std::uint64_t offset, std::span<const std::uint8_t> packet) {
        return append(offset, packet, [](const auto&...) {});
    }

    template<class Visit> void finish(Visit&& visit) {
        require_live();
        auto worker = std::move(live_);
        auto result = drain(worker, scratch_);
        finished_ = true;
        if (result.output_frames)
            visit(std::as_const(result), std::span<const float>(scratch_.pcm), 0u, result.output_frames);
    }

    void finish() { finish([](const auto&...) {}); }

    std::uint64_t decoded_frames() const noexcept { return frames_; }
    std::uint64_t frames() const noexcept { return finished_ ? frames_ : frames_ - std::min<std::uint64_t>(frames_, delay_); }
    std::uint32_t sample_rate() const noexcept { return rate_; }
    std::uint32_t channels() const noexcept { return channels_; }
    std::uint32_t delay_samples() const noexcept { return delay_; }
    std::size_t checkpoints() const noexcept { return points_.size(); }
    std::span<const ooa_speaker> speakers() const noexcept { return speakers_; } // Empty for ears.
    std::uint64_t checkpoint_frame(std::uint64_t start) const { return locate(start).frame; }

    // read_at(offset, bytes) fills the entire AU or throws. Only the requested
    // PCM is selected: take count frames at first * channels() in each block.
    // The block itself retains the renderer clock and may include a filter tail.
    template<class ReadAt, class Visit>
    Cost read(std::uint64_t start, std::uint64_t count, std::uint64_t epoch,
              ReadAt&& read_at, Visit&& visit) const {
        const auto& point = locate(start);
        if (!count || count > frames() - start) throw std::out_of_range("range_out_of_bounds");
        auto worker = clone(point.worker, epoch);
        Cost cost{start - point.frame, 0};
        auto skip = cost.preroll_frames + delay_;
        Scratch scratch;
        const auto deliver = [&](const ooa_render_result& result) {
            const auto first = static_cast<std::uint32_t>(std::min<std::uint64_t>(skip, result.output_frames));
            skip -= first;
            const auto take = static_cast<std::uint32_t>(std::min<std::uint64_t>(count, result.output_frames - first));
            if (take) visit(result, std::span<const float>(scratch.pcm), first, take);
            count -= take;
        };
        std::vector<std::uint8_t> bytes;
        for (auto i = point.packet; count && i < packets_.size(); ++i) {
            const auto& p = packets_[i];
            bytes.resize(p.size);
            read_at(p.offset, std::span(bytes));
            cost.bytes_read += p.size;
            PacketInfo info{};
            deliver(process(worker, p.offset, bytes, scratch, info));
        }
        if (count) deliver(drain(worker, scratch));
        if (count) throw std::runtime_error("short DTS-UHD replay");
        return cost;
    }

private:
    ooa_api_v1 api_{};
    Worker live_;
    Scratch scratch_;
    std::vector<Packet> packets_;
    std::vector<Point> points_;
    std::vector<ooa_speaker> speakers_;
    std::uint64_t interval_, frames_{};
    std::size_t limit_;
    std::uint32_t rate_, channels_{}, delay_{};
    bool finished_{};

    void require_live() const {
        if (!live_.reader) throw std::logic_error("DTS-UHD index closed");
    }

    static void check(ooa_status status) {
        if (status != OOA_OK) throw std::runtime_error("DTS-UHD worker status " + std::to_string(status));
    }

    Worker clone(const Worker& source, std::uint64_t epoch) const {
        ooa_dts_reader* reader{};
        check(api_.dts_clone(source.reader.get(), epoch, &reader));
        Worker result;
        result.reader = Reader(reader, api_.dts_destroy);
        ooa_renderer* renderer{};
        check(api_.renderer_clone(source.renderer.get(), epoch, &renderer));
        result.renderer = Renderer(renderer, api_.renderer_destroy);
        return result;
    }

    const Point& locate(std::uint64_t frame) const {
        if (frame >= frames()) throw std::out_of_range("range_out_of_bounds");
        return *std::prev(std::upper_bound(points_.begin(), points_.end(), frame,
            [](std::uint64_t f, const Point& p) { return f < p.frame; }));
    }

    void save() {
        if (points_.size() == limit_) {
            // Keep the origin and every second snapshot, including for
            // irregular frame lengths. Never evict all early seek points.
            interval_ *= 2;
            std::size_t keep = 1;
            for (std::size_t i = 2; i < points_.size(); i += 2)
                points_[keep++] = std::move(points_[i]);
            points_.resize(keep);
            if (frames_ - points_.back().frame < interval_) return;
        }
        points_.push_back({frames_, packets_.size(), clone(live_, 0)});
    }

    ooa_render_result process(Worker& worker, std::uint64_t offset, std::span<const std::uint8_t> packet,
                              Scratch& scratch, PacketInfo& info) const {
        ooa_frame* raw{};
        std::uint32_t used{};
        const auto status = api_.dts_push(worker.reader.get(), packet.data(),
                                           static_cast<std::uint32_t>(packet.size()), &used, &raw);
        if (status != OOA_OK) {
            ooa_diagnostic d{};
            d.struct_size = sizeof(d);
            if (api_.dts_diagnostic(worker.reader.get(), &d) == OOA_OK && d.message)
                throw std::runtime_error(std::string(d.message) + " in AU at byte " + std::to_string(offset));
            check(status);
        }
        std::unique_ptr<ooa_frame, decltype(api_.frame_release)> frame(raw, api_.frame_release);
        ooa_frame_info decoded{};
        decoded.struct_size = sizeof(decoded);
        check(api_.frame_info(raw, &decoded));
        info = {decoded.sample_count, decoded.signal_count};
        auto buffer = scratch.prepare(decoded.sample_count, channels_);
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        check(api_.renderer_process(worker.renderer.get(), raw, &buffer, &result));
        return result;
    }

    ooa_render_result drain(Worker& worker, Scratch& scratch) const {
        ooa_frame* frame{};
        const auto end = api_.dts_finish(worker.reader.get(), &frame);
        if (end != OOA_END) check(end);
        ooa_render_result result{};
        result.struct_size = sizeof(result);
        const auto status = api_.renderer_drain(worker.renderer.get(), &result);
        if (status == OOA_END) return result;
        if (status != OOA_NEED_OUTPUT) check(status);
        auto buffer = scratch.prepare(result.required_frames, channels_);
        check(api_.renderer_drain_audio(worker.renderer.get(), &buffer, &result));
        return result;
    }
};

} // namespace ooa

// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include "fixtures/ffmpeg/mono_frame.hpp"
#include "lifetime_support.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <numbers>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using lifetime::Digest;
using lifetime::view;

constexpr std::uint32_t rate = 48000, au_samples = 1536;
constexpr std::int64_t pts_origin = 7093;
constexpr std::uint64_t byte_origin = 20;
constexpr unsigned max_joc_sequence = 1023, first_joc_sequence = 1019;
constexpr unsigned first_wrapped_au = max_joc_sequence + 1 - first_joc_sequence;
ooa_api_v1 api{};

using Bytes = std::vector<std::uint8_t>;
using Decoder = std::unique_ptr<ooa_decoder, decltype(api.decoder_destroy)>;
using Frame = std::unique_ptr<const ooa_frame, decltype(api.frame_release)>;
using Renderer = std::unique_ptr<ooa_renderer, decltype(api.renderer_destroy)>;

Decoder make_decoder(std::uint64_t epoch, std::uint32_t intent = OOA_COMPLETE_SCENE,
                     std::uint32_t mode = OOA_ACCESS_UNIT) {
    auto config = view<ooa_decoder_config>();
    config.intent = intent;
    config.input_mode = mode;
    config.epoch = epoch;
    ooa_decoder* decoder{};
    CHECK(api.decoder_create(&config, &decoder) == OOA_OK);
    return {decoder, api.decoder_destroy};
}

void push(ooa_decoder* decoder, std::span<const std::uint8_t> bytes, std::uint64_t epoch, std::uint64_t offset) {
    auto input = view<ooa_input>();
    input.bytes = bytes.data();
    input.byte_count = bytes.size();
    input.epoch = epoch;
    input.offset_known = 1;
    input.source_byte_offset = byte_origin + offset;
    if (!offset) input.pts = {pts_origin, {1, rate}, 1, 0};
    std::uint64_t consumed{};
    CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == bytes.size());
}

ooa_stream_config accept(ooa_decoder* decoder, std::uint64_t epoch) {
    auto config = view<ooa_stream_config>();
    CHECK(api.decoder_pending_config(decoder, &config) == OOA_OK);
    CHECK(api.decoder_accept_config(decoder, config.config_id, epoch) == OOA_OK);
    // The configuration's borrowed arrays expire on acceptance.
    return config;
}

int joc_sequence_bit(const Bytes& bytes) {
    // Inspect locates the JOC payload inside the bounded auxiliary data.
    auto decoder = make_decoder(1, OOA_INSPECT);
    push(decoder.get(), bytes, 1, 0);
    ooa_frame* raw{};
    CHECK(api.decoder_receive(decoder.get(), &raw) == OOA_CONFIG_CHANGED);
    accept(decoder.get(), 1);
    CHECK(api.decoder_receive(decoder.get(), &raw) == OOA_OK && raw);
    const Frame frame{raw, api.frame_release};
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(frame.get(), &info) == OOA_OK);
    const auto& joc = info.inspect_joc_source;
    CHECK(info.joc_decoded && joc.known && !joc.word_swapped && joc.source_byte_offset == byte_origin);
    auto blob = view<ooa_blob_view>();
    CHECK(api.frame_blob(frame.get(), joc.blob_index, &blob) == OOA_OK);
    CHECK(std::string_view(blob.format_namespace).ends_with("auxdata"));
    // TS 103 420: dmix_config, num_objs, ext_config and clip gain precede sequence_count.
    constexpr int header_bits = 3 + 6 + 3 + 3 + 5;
    CHECK(joc.bit_count >= header_bits + 10 && joc.source_bit_offset >= blob.source_bit_offset);
    CHECK(joc.source_bit_offset - blob.source_bit_offset + joc.bit_count <= blob.bit_count);
    return static_cast<int>(joc.source_bit_offset) + header_bits;
}

using Signals = std::array<std::span<const float>, 2>;

Signals read_scene(const ooa_frame* frame, const ooa_frame_info& info, Digest& digest) {
    CHECK(info.signal_count == 2 && info.element_count == 2 && info.source_count && info.update_count);
    Signals rows{};
    for (std::uint32_t i = 0; i < rows.size(); ++i) {
        auto signal = view<ooa_signal_view>();
        CHECK(api.frame_signal(frame, i, &signal) == OOA_OK);
        CHECK(signal.samples && signal.sample_stride == 1 && signal.sample_count == info.sample_count);
        auto element = view<ooa_element_view>();
        CHECK(api.frame_element(frame, i, &element) == OOA_OK);
        CHECK(element.kind == OOA_OAMD_BED && element.bed_role == OOA_BED_TOP_BACK_LEFT + i);
        CHECK(element.joc_row == i && element.signal_count == 1 && element.signal_ids[0] == signal.signal_id);
        digest.add(signal.signal_id);
        digest.add(element.element_id);
        rows[i] = {signal.samples, signal.sample_count};
        for (float sample : rows[i]) {
            CHECK(std::isfinite(sample));
            digest.add_sample(sample);
        }
    }
    digest.add(info.source_count);
    for (std::uint32_t i = 0; i < info.source_count; ++i) {
        auto source = view<ooa_source_view>();
        CHECK(api.frame_source(frame, i, &source) == OOA_OK);
        CHECK(source.payload && source.payload_bytes && source.applies_at_known);
        digest.add(source.access_unit);
        digest.add(source.source_byte_offset);
        digest.add(source.source_bit_offset);
        digest.add(source.applies_at);
        digest.add(source.audio_owner);
        digest.add_bytes({source.payload, static_cast<std::size_t>(source.payload_bytes)});
    }
    digest.add(info.update_count);
    for (std::uint32_t i = 0; i < info.update_count; ++i) {
        auto update = view<ooa_update_view>();
        CHECK(api.frame_update(frame, i, &update) == OOA_OK);
        CHECK(update.native_state && update.effective_state && update.absolute_time_known && update.slot_known);
        digest.add(update.element_id);
        digest.add(update.slot.bed_role);
        digest.add(update.activation);
        digest.add(update.source_index);
        digest.add(update.begin_sample);
        digest.add(update.end_sample);
        digest.add(update.native_state->active);
        digest.add(update.effective_state->active);
        digest.add(std::bit_cast<std::uint64_t>(update.effective_state->gain_db.value));
    }
    digest.add(info.blob_count);
    for (std::uint32_t i = 0; i < info.blob_count; ++i) {
        auto blob = view<ooa_blob_view>();
        CHECK(api.frame_blob(frame, i, &blob) == OOA_OK);
        CHECK(blob.bytes && blob.byte_count);
        digest.add(blob.source_bit_offset);
        digest.add(blob.bit_count);
        digest.add_bytes({blob.bytes, static_cast<std::size_t>(blob.byte_count)});
    }
    return rows;
}

struct HeldFrame {
    Frame frame{nullptr, api.frame_release};
    Digest digest{};
    std::uint64_t epoch{}, config_id{};
    std::int64_t start{};

    void capture(const ooa_frame* source, const ooa_frame_info& info, Digest summary) {
        api.frame_retain(source);
        frame.reset(source);
        digest = summary;
        epoch = info.epoch;
        config_id = info.config_id;
        start = info.start_sample;
    }
    void verify() const {
        auto info = view<ooa_frame_info>();
        CHECK(api.frame_info(frame.get(), &info) == OOA_OK);
        CHECK(info.epoch == epoch && info.config_id == config_id && info.start_sample == start);
        Digest current;
        read_scene(frame.get(), info, current);
        CHECK(current == digest);
    }
};

struct Layout {
    std::string_view name;
    std::uint32_t preset, channels;
    std::array<std::uint32_t, 16> roles;
    unsigned left, right;
    float gain;
};

constexpr float fold = std::numbers::sqrt2_v<float> / 2;
constexpr std::array layouts{
    Layout{"2_0", OOA_STEREO, 2, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT}, 0, 1, .5f},
    Layout{"5_1", OOA_5_1, 6, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                               OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT}, 4, 5, fold},
    Layout{"5_1_2", OOA_5_1_2_TOP_SIDE, 8, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                            OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT,
                                            OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT}, 6, 7, fold},
    Layout{"7_1", OOA_7_1, 8, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                               OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT}, 4, 5, fold},
    Layout{"7_1_2", OOA_7_1_2_TOP_SIDE, 10, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                             OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                             OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT}, 8, 9, fold},
    Layout{"5_1_4", OOA_5_1_4, 10, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
                                    OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT}, 8, 9, 1.f},
    Layout{"7_1_4", OOA_7_1_4, 12, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT},
           10, 11, 1.f},
    Layout{"7_1_6", OOA_7_1_6, 14, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT,
                                    OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT}, 12, 13, 1.f},
    Layout{"9_1_4", OOA_9_1_4, 14, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_WIDE_LEFT, OOA_WIDE_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
                                    OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT}, 12, 13, 1.f},
    Layout{"9_1_6", OOA_9_1_6, 16, {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                    OOA_WIDE_LEFT, OOA_WIDE_RIGHT, OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT,
                                    OOA_TOP_SIDE_LEFT, OOA_TOP_SIDE_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT},
           14, 15, 1.f},
};

struct Output {
    Renderer renderer{nullptr, api.renderer_destroy};
    std::vector<std::array<float, au_samples>> pcm;
    std::array<float, 2> peak{};
    Digest digest{};

    void prepare(const Layout& layout, std::uint64_t epoch) {
        peak = {};
        digest = {};
        if (renderer) {
            CHECK(api.renderer_reset(renderer.get(), epoch) == OOA_OK);
            return;
        }
        pcm.resize(layout.channels);
        auto config = view<ooa_render_config>();
        config.profile = OOA_OAMD_PROFILE;
        config.layout = layout.preset;
        config.sample_rate = rate;
        config.epoch = epoch;
        config.cold_start_first_target = 1;
        ooa_renderer* raw{};
        CHECK(api.renderer_create(&config, &raw) == OOA_OK);
        renderer.reset(raw);
        for (std::uint32_t ch = 0; ch < layout.channels; ++ch) {
            auto speaker = view<ooa_speaker_view>();
            CHECK(api.renderer_speaker(renderer.get(), ch, &speaker) == OOA_OK);
            CHECK(speaker.speaker.role == layout.roles[ch]);
        }
    }

    void render(const Layout& layout, const ooa_frame* frame, const ooa_frame_info& info,
                const Signals& signals, bool retry = false) {
        std::array<float*, 16> planes{};
        for (std::uint32_t ch = 0; ch < layout.channels; ++ch) {
            planes[ch] = pcm[ch].data();
            std::fill_n(planes[ch], info.sample_count, std::numeric_limits<float>::quiet_NaN());
        }
        const ooa_audio_buffer buffer{sizeof(ooa_audio_buffer), layout.channels, au_samples, planes.data(), nullptr};
        if (retry) lifetime::short_output(api, renderer.get(), frame, buffer, info.sample_count);
        auto result = view<ooa_render_result>();
        CHECK(api.renderer_process(renderer.get(), frame, &buffer, &result) == OOA_OK);
        CHECK(result.required_frames == info.sample_count && result.committed_frames == info.sample_count &&
              result.output_frames == info.sample_count && result.start_sample == info.start_sample &&
              result.epoch == info.epoch && result.filter_tail == info.filter_tail);
        CHECK(result.codec_valid.begin_known && result.codec_valid.end_known &&
              result.codec_valid.begin == info.codec_valid.begin && result.codec_valid.end == info.codec_valid.end);
        CHECK(result.native_profile_known && result.native_profile == OOA_NATIVE_RENDER_S420_S448_V2);

        for (unsigned ch = 0; ch < layout.channels; ++ch) {
            const auto samples = std::span(pcm[ch]).first(info.sample_count);
            if (ch != layout.left && ch != layout.right) {
                for (float sample : samples) {
                    CHECK(sample == 0.f);
                    digest.add_sample(sample);
                }
                continue;
            }
            const auto row = ch == layout.right;
            for (std::size_t i = 0; i < samples.size(); ++i) {
                const float expected = info.start_sample + std::int64_t(i) >= 0 ? signals[row][i] * layout.gain : 0.f;
                CHECK(std::abs(samples[i] - expected) <= 1e-7f);
                peak[row] = std::max(peak[row], std::abs(samples[i]));
                digest.add_sample(samples[i]);
            }
        }
    }
};

// Repeating a sequence number forces a configuration boundary after each
// AU. At the boundary the old tail precedes the next configuration event.
void cancel_stream(Bytes packet, int sequence_bit, Digest reference) {
    eac3_fixture::write(packet, sequence_bit, 10, first_joc_sequence);
    eac3_fixture::update_crc(packet);
    Bytes stream;
    for (unsigned i = 0; i < 3; ++i) stream.insert(stream.end(), packet.begin(), packet.end());
    const auto size = packet.size();
    lifetime::cancellation_cycles(au_samples, [&] {
        auto decoder = make_decoder(1, OOA_COMPLETE_SCENE, OOA_BYTE_STREAM);
        auto* d = decoder.get();
        auto input = view<ooa_input>();
        input.offset_known = 1;
        auto offer = [&](std::size_t at, std::size_t n, ooa_status status, std::size_t expected) {
            input.bytes = stream.data() + at;
            input.byte_count = n;
            input.source_byte_offset = byte_origin + at;
            std::uint64_t consumed = n;
            CHECK(api.decoder_push(d, &input, &consumed) == status && consumed == expected);
        };
        input.epoch = 1;
        offer(0, size - 1, OOA_OK, size - 1);
        CHECK(api.decoder_finish(d) == OOA_OK);
        ooa_frame* raw{};
        CHECK(api.decoder_receive(d, &raw) == OOA_TRUNCATED && !raw);
        auto diagnostic = view<ooa_diagnostic>();
        CHECK(api.decoder_diagnostic(d, &diagnostic) == OOA_OK && diagnostic.status == OOA_TRUNCATED &&
              diagnostic.stage == OOA_STAGE_FRAMING && diagnostic.byte_known &&
              diagnostic.source_byte_offset == byte_origin);

        // Cancel both an incomplete syncframe and a fully accepted AU
        // before its first receive. Neither may leak into the next epoch.
        CHECK(api.decoder_reset(d, ++input.epoch) == OOA_OK);
        offer(0, size / 2, OOA_OK, size / 2);
        CHECK(api.decoder_receive(d, &raw) == OOA_NEED_INPUT && !raw);
        CHECK(api.decoder_reset(d, ++input.epoch) == OOA_OK);
        offer(0, 2 * size, OOA_OK, 2 * size);
        CHECK(api.decoder_receive(d, &raw) == OOA_CONFIG_CHANGED && !raw);
        const auto abandoned = accept(d, input.epoch);
        CHECK(api.decoder_finish(d) == OOA_OK);

        HeldFrame held;
        std::uint64_t cancelled_id{};
        for (const auto& target : layouts) {
            CHECK(api.decoder_reset(d, ++input.epoch) == OOA_OK);
            CHECK(api.decoder_receive(d, &raw) == OOA_NEED_INPUT && !raw);
            if (cancelled_id) held.verify();
            // Split the sync word, then offer the rest in one call. One AU
            // is ready, one is lookahead, and the third stays with the host.
            offer(0, 1, OOA_OK, 1);
            offer(1, stream.size() - 1, OOA_OK, 2 * size - 1);
            offer(2 * size, size, OOA_NEED_OUTPUT, 0);
            CHECK(api.decoder_receive(d, &raw) == OOA_CONFIG_CHANGED && !raw);
            offer(2 * size, size, OOA_NEED_OUTPUT, 0);
            const auto stale = cancelled_id ? cancelled_id : abandoned.config_id;
            CHECK(api.decoder_accept_config(d, stale, input.epoch) == OOA_INVALID_ARGUMENT);
            const auto active = accept(d, input.epoch);
            CHECK(active.config_id > stale && active.start_sample == 0 && active.access_unit == 0);
            Output output;
            output.prepare(target, input.epoch);
            for (bool tail : {false, true}) {
                if (tail) offer(2 * size, size, OOA_OK, size);
                CHECK(api.decoder_receive(d, &raw) == OOA_OK && raw);
                const Frame frame{raw, api.frame_release};
                auto info = view<ooa_frame_info>();
                CHECK(api.frame_info(raw, &info) == OOA_OK && info.epoch == input.epoch &&
                      info.config_id == active.config_id && info.access_unit == 0 && bool(info.filter_tail) == tail);
                CHECK(info.start_sample == (tail ? std::int64_t{au_samples} : 0) - active.delay_samples &&
                      info.sample_count == (tail ? active.tail_samples : au_samples));
                Digest summary;
                const auto signals = read_scene(raw, info, summary);
                if (!tail) {
                    CHECK(summary == reference);
                    held.capture(raw, info, summary);
                }
                output.render(target, raw, info, signals, true);
            }
            CHECK(api.decoder_receive(d, &raw) == OOA_CONFIG_CHANGED && !raw);
            auto pending = view<ooa_stream_config>();
            CHECK(api.decoder_pending_config(d, &pending) == OOA_OK && pending.config_id > active.config_id &&
                  pending.access_unit == 1 && pending.start_sample == au_samples);
            cancelled_id = pending.config_id;
        }
        decoder.reset();
        held.verify();
    });
}

void checkpoint(std::string_view phase, std::uint32_t cycle, std::uint32_t au) {
    lifetime::checkpoint(phase, cycle, "au", au);
}

struct RunResult {
    Digest scene;
    std::array<Digest, layouts.size()> output;
    bool operator==(const RunResult&) const = default;
};

using HeldFrames = std::array<HeldFrame, 2>;
using Outputs = std::array<Output, layouts.size()>;

RunResult run(ooa_decoder* decoder, Outputs& outputs, Bytes packet, int sequence_bit, std::uint32_t count,
              std::uint64_t epoch, std::uint64_t& last_config_id, std::uint32_t cycle,
              bool measure, HeldFrames* keep = nullptr, std::uint32_t mode = OOA_ACCESS_UNIT) {
    const bool fragmented = mode == OOA_BYTE_STREAM;
    ooa_stream_config config{};
    RunResult result{};
    lifetime::LiveAllocations live;
    std::uint64_t sequence{};
    std::int64_t next_sample{}, valid_samples{}, tail_samples{};
    const std::int64_t input_samples = std::int64_t(count) * au_samples;
    const auto consume = [&](const ooa_frame* frame, std::uint32_t au, bool tail) {
        auto info = view<ooa_frame_info>();
        CHECK(api.frame_info(frame, &info) == OOA_OK);
        CHECK(info.profile == OOA_OAMD_PROFILE && info.epoch == epoch && info.config_id == config.config_id);
        CHECK(info.base_decoded && info.joc_decoded && info.oamd_decoded && info.signals_reconstructed && info.scene_bound);
        CHECK(info.sequence == sequence++ && info.access_unit == au && info.source_known &&
              info.source_byte_offset == byte_origin + std::uint64_t(au) * packet.size());
        CHECK(info.delay_samples == config.delay_samples && info.tail_samples == config.tail_samples);
        CHECK(info.sample_rate == rate && info.start_sample == next_sample && bool(info.filter_tail) == tail);
        CHECK(info.sample_count && info.sample_count <= au_samples && (tail || info.sample_count == au_samples));
        CHECK(info.pts.valid && info.pts.ticks * info.pts.time_base.num * rate ==
              (pts_origin + info.start_sample) * info.pts.time_base.den);
        const auto limit = [&](std::int64_t sample) {
            return std::clamp(sample - info.start_sample, std::int64_t{0}, std::int64_t(info.sample_count));
        };
        CHECK(info.codec_valid.begin_known && info.codec_valid.end_known &&
              info.codec_valid.begin == limit(0) && info.codec_valid.end == limit(input_samples));
        next_sample += info.sample_count;
        valid_samples += info.codec_valid.end - info.codec_valid.begin;
        if (tail) tail_samples += info.sample_count;

        Digest summary;
        const auto signals = read_scene(frame, info, summary);
        result.scene.add(summary.value);
        if (keep && (au == 0 || au == first_wrapped_au) && !tail)
            (*keep)[au != 0].capture(frame, info, summary);
        for (std::size_t i = 0; i < outputs.size(); ++i)
            outputs[i].render(layouts[i], frame, info, signals);
    };

    const auto feed = [&](std::uint32_t au) {
        const unsigned seq = (first_joc_sequence - 1 + au % max_joc_sequence) % max_joc_sequence + 1;
        eac3_fixture::write(packet, sequence_bit, 10, seq);
        eac3_fixture::update_crc(packet);
        auto bytes = std::span{packet};
        const auto offset = std::uint64_t(au) * bytes.size();
        if (!fragmented) return push(decoder, bytes, epoch, offset);

        // Move the split through the sync word, metadata and final CRC.
        const auto split = 1 + au % (bytes.size() - 1);
        push(decoder, bytes.first(split), epoch, offset);
        ooa_frame* pending{};
        CHECK(api.decoder_receive(decoder, &pending) == OOA_NEED_INPUT && !pending);
        push(decoder, bytes.subspan(split), epoch, offset + split);
    };
    // The byte stream needs one complete primary syncframe of lookahead.
    if (fragmented) feed(0);
    for (std::uint32_t au = 0; au < count; ++au) {
        if (fragmented && au + 1 == count)
            CHECK(api.decoder_finish(decoder) == OOA_OK);
        else
            feed(fragmented ? au + 1 : au);
        ooa_frame* raw{};
        auto status = api.decoder_receive(decoder, &raw);
        if (!au) {
            CHECK(status == OOA_CONFIG_CHANGED && !raw);
            config = accept(decoder, epoch);
            CHECK(config.config_id > last_config_id && config.epoch == epoch && config.start_sample == 0 &&
                  config.sample_rate == rate && config.profile == OOA_OAMD_PROFILE &&
                  config.downmix_known && config.downmix_config == 0 && config.slot_count == 2 &&
                  config.delay_samples == 577 && config.tail_samples == 1152);
            last_config_id = config.config_id;
            next_sample = -std::int64_t(config.delay_samples);
            for (std::size_t i = 0; i < outputs.size(); ++i) outputs[i].prepare(layouts[i], epoch);
            status = api.decoder_receive(decoder, &raw);
        }
        CHECK(status == OOA_OK && raw); // A second configuration event fails the continuous run.
        {
            const Frame frame{raw, api.frame_release};
            consume(frame.get(), au, false);
        }
        const auto done = au + 1;
        if (!fragmented || done < count) {
            CHECK(api.decoder_receive(decoder, &raw) == OOA_NEED_INPUT && !raw);
            if ((cycle == 2 || fragmented) && done >= count / 2) live.observe();
        }
        const auto quarter = count / 4;
        if (measure && (done == std::min(count, 1000u) || done == quarter || done == 2 * quarter ||
                        done == 3 * quarter || done == count))
            checkpoint("steady", cycle, done);
    }

    if (cycle == 2 || fragmented)
        live.check(fragmented ? "fragmented" : "streaming", layouts.front().channels * au_samples);
    if (!fragmented) CHECK(api.decoder_finish(decoder) == OOA_OK);
    for (;;) {
        ooa_frame* raw{};
        const auto status = api.decoder_receive(decoder, &raw);
        if (status == OOA_END) {
            CHECK(!raw);
            break;
        }
        CHECK(status == OOA_OK && raw && tail_samples < config.tail_samples);
        const Frame frame{raw, api.frame_release};
        consume(frame.get(), count - 1, true);
    }
    CHECK(valid_samples == input_samples && tail_samples == config.tail_samples);
    CHECK(next_sample == input_samples - config.delay_samples + config.tail_samples);
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        auto drain = view<ooa_render_result>();
        CHECK(api.renderer_drain(outputs[i].renderer.get(), &drain) == OOA_END && drain.output_frames == 0);
        CHECK(outputs[i].peak[0] > .01f && outputs[i].peak[1] > .01f);
        result.output[i] = outputs[i].digest;
    }
    if (measure) checkpoint("drained", cycle, count);
    return result;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2 && argc != 3)
        throw std::runtime_error("usage: ooa_stream_lifetime_tests FIXTURE.ec3 [AUs_PER_CYCLE]");
    std::uint32_t count = 32;
    const bool measure = argc == 3;
    if (measure) {
        count = lifetime::parse_count(argv[2], first_wrapped_au + 1);
    }
    CHECK(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    std::ifstream file{argv[1], std::ios::binary};
    CHECK(file);
    const Bytes fixture{std::istreambuf_iterator<char>(file), {}};
    const auto sequence_bit = joc_sequence_bit(fixture);

    HeldFrames held{};
    Outputs outputs{};
    std::uint64_t config_id{};
    if (measure) checkpoint("baseline", 0, 0);
    auto decoder = make_decoder(10);
    const auto initial = run(decoder.get(), outputs, fixture, sequence_bit, count, 10, config_id, 1, measure, &held);
    for (std::uint32_t cycle = 2; cycle <= 3; ++cycle) {
        const std::uint64_t epoch = 9 + cycle;
        CHECK(api.decoder_reset(decoder.get(), epoch) == OOA_OK);
        for (const auto& frame : held) frame.verify();
        if (measure) checkpoint("reset", cycle, 0);
        CHECK(run(decoder.get(), outputs, fixture, sequence_bit, count, epoch, config_id, cycle, measure) == initial);
    }
    decoder.reset();
    for (auto& output : outputs) output.renderer.reset();
    for (const auto& frame : held) frame.verify();
    if (measure) checkpoint("sessions_destroyed_frames_held", 3, count);
    for (auto& frame : held) lifetime::release_held(api, frame.frame);
    if (measure) checkpoint("held_frames_released", 3, count);

    constexpr auto mode = OOA_BYTE_STREAM;
    auto fresh = make_decoder(20, OOA_COMPLETE_SCENE, mode);
    config_id = 0;
    CHECK(run(fresh.get(), outputs, fixture, sequence_bit, count, 20, config_id, 4, measure, nullptr, mode) == initial);
    fresh.reset();
    for (auto& output : outputs) output.renderer.reset();
    if (measure) checkpoint("fresh_sessions_destroyed", 4, count);
    cancel_stream(fixture, sequence_bit, held[0].digest);
    if (measure) checkpoint("cancelled", 4, count);
    std::cout << "cycles=4 resets=2 aus_per_cycle=" << count
              << " scene_digest=" << std::hex << initial.scene.value;
    for (std::size_t i = 0; i < layouts.size(); ++i)
        std::cout << " pcm_" << layouts[i].name << "_digest=" << initial.output[i].value;
    std::cout << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

// SPDX-License-Identifier: Apache-2.0
// An ABI 1.5 decoder host. Compare the same JOC stream under both clip
// policies, including preroll, filter tail and the stereo fold-down.
#include <ooa/ooa.h>
#include "../../fixtures/ffmpeg/mono_frame.hpp"
#include "../../lifetime_support.hpp"
#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>

namespace {
using lifetime::view;
using Bytes = std::vector<uint8_t>;
using Pcm = std::array<std::vector<float>, 2>;
static_assert(OOA_ABI_MAJOR == 1 && OOA_ABI_MINOR == 5);
ooa_api_v1 api{};
constexpr int64_t pts = (INT64_C(1) << 53) + 1;
constexpr int64_t au = 1536, delay = 577, tail = 1152, count = 3;

Bytes stream(Bytes unit) {
    // The authored c_api_room.ec3 JOC payload starts at bit 3325. After
    // dmix_config, num_objs and ext_config, write x=5, y=0 and sequence.
    constexpr int clip = 3325 + 3 + 6 + 3;
    eac3_fixture::write(unit, clip, 8, 5u << 5);
    Bytes result;
    for (unsigned i = 1; i <= count; ++i) {
        eac3_fixture::write(unit, clip + 8, 10, i);
        eac3_fixture::update_crc(unit);
        result.insert(result.end(), unit.begin(), unit.end());
    }
    return result;
}

void check_gain(const ooa_frame* frame, const ooa_frame_info& info, uint32_t policy) {
    uint32_t seen = 0;
    for (uint32_t i = 0; i < info.gain_count; ++i) {
        auto g = view<ooa_gain_view>();
        CHECK(api.frame_gain(frame, i, &g) == OOA_OK && g.kind <= OOA_GAIN_HEAVY_COMPRESSION);
        CHECK(!(seen & (1u << g.kind)));
        seen |= 1u << g.kind;
        if (g.kind == OOA_GAIN_CLIP) {
            CHECK(g.raw_x == 5 && g.raw_y == 0 && g.policy == policy && g.applied && g.ramp_known);
            CHECK(g.start_linear == g.linear && g.linear == (policy == OOA_CLIP_ENCODED_DOWNMIX ? 2.0 : 1.0));
            CHECK(g.begin_sample == info.start_sample + delay && g.end_sample == g.begin_sample + 256);
        } else {
            CHECK(g.parameter_known && g.parameter == 0 && !g.applied && g.linear == 1);
        }
    }
    const unsigned backend = (1u << OOA_GAIN_DRC_SCALE) | (1u << OOA_GAIN_TARGET_LEVEL) |
                             (1u << OOA_GAIN_HEAVY_COMPRESSION);
    CHECK(seen == (backend | (info.filter_tail ? 0u : 1u << OOA_GAIN_CLIP)));
}

enum class Feed { units, whole, single, random };

Pcm decode(ooa_decoder* decoder, uint64_t epoch, const Bytes& bytes, uint32_t policy, Feed feed) {
    ooa_render_config config{sizeof(config)};
    config.profile = OOA_OAMD_PROFILE;
    config.layout = OOA_STEREO;
    config.sample_rate = 48000;
    config.epoch = epoch;
    ooa_renderer* raw{};
    CHECK(api.renderer_create(&config, &raw) == OOA_OK);
    std::unique_ptr<ooa_renderer, decltype(api.renderer_destroy)> renderer(raw, api.renderer_destroy);
    Pcm pcm;
    int64_t at = -delay;
    uint64_t config_id{};
    const auto receive = [&](ooa_status until) {
        for (;;) {
            ooa_frame* f{};
            const auto status = api.decoder_receive(decoder, &f);
            if (status == until) {
                CHECK(!f);
                return;
            }
            if (status == OOA_CONFIG_CHANGED) {
                auto pending = view<ooa_stream_config>();
                CHECK(!f && !config_id && api.decoder_pending_config(decoder, &pending) == OOA_OK);
                config_id = pending.config_id;
                CHECK(pending.delay_samples == delay && pending.tail_samples == tail);
                CHECK(api.decoder_accept_config(decoder, config_id, epoch) == OOA_OK);
                continue;
            }
            CHECK(status == OOA_OK && f);
            std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(f, api.frame_release);
            auto info = view<ooa_frame_info>();
            CHECK(api.frame_info(f, &info) == OOA_OK && info.epoch == epoch && info.config_id == config_id);
            CHECK(info.start_sample == at && info.sample_count > 0 && info.sample_count <= au && info.signal_count == 2);
            CHECK(info.filter_tail == (at >= au * count - delay));
            // One tick at 90 kHz is eight at 720 kHz, one sample is fifteen.
            const auto t = info.pts;
            CHECK(t.valid && t.time_base.num == 1 && t.time_base.den > 0 && 720000 % t.time_base.den == 0);
            const auto expected = pts * 8 + at * 15;
            const auto scale = 720000 / t.time_base.den;
            CHECK(expected % scale == 0 && t.ticks == expected / scale);
            check_gain(f, info, policy);
            float block[2][au];
            float* planes[]{block[0], block[1]};
            ooa_audio_buffer buffer{sizeof(buffer), 2, au, planes};
            auto rendered = view<ooa_render_result>();
            CHECK(api.renderer_process(renderer.get(), f, &buffer, &rendered) == OOA_OK);
            CHECK(rendered.start_sample == at && rendered.output_frames == info.sample_count);
            for (uint32_t ch = 0; ch < 2; ++ch) {
                auto signal = view<ooa_signal_view>();
                CHECK(api.frame_signal(f, ch, &signal) == OOA_OK && signal.sample_count == info.sample_count);
                for (uint32_t n = 0; n < info.sample_count; ++n) {
                    const auto x = signal.samples[n * signal.sample_stride];
                    CHECK(std::abs(block[ch][n] - (at + n < 0 ? 0.f : .5f * x)) <= 1e-7f);
                    pcm[ch].push_back(x);
                }
            }
            at += info.sample_count;
        }
    };
    std::minstd_rand rng(53);
    unsigned retries = 0;
    for (size_t offset = 0; offset < bytes.size();) {
        auto input = view<ooa_input>();
        input.epoch = epoch;
        input.bytes = bytes.data() + offset;
        input.byte_count = bytes.size() - offset;
        if (feed == Feed::units) input.byte_count = bytes.size() / count;
        if (feed == Feed::single) input.byte_count = 1;
        if (feed == Feed::random) input.byte_count = std::min<uint64_t>(input.byte_count, 1 + rng() % 127);
        if (!offset) input.pts = {pts, {1, 90000}, 1, 0};
        uint64_t used{};
        auto status = api.decoder_push(decoder, &input, &used);
        if (status == OOA_NEED_OUTPUT) {
            CHECK(used == 0);
            ++retries;
            receive(OOA_NEED_INPUT);
            status = api.decoder_push(decoder, &input, &used);
        }
        CHECK(status == OOA_OK && used > 0 && used <= input.byte_count);
        if (feed == Feed::units) CHECK(used == input.byte_count);
        offset += used;
    }
    CHECK(retries && api.decoder_finish(decoder) == OOA_OK);
    receive(OOA_END);
    CHECK(at == au * count - delay + tail);
    return pcm;
}

Pcm run(const Bytes& bytes, uint32_t policy) {
    auto cfg = view<ooa_decoder_config>();
    cfg.intent = OOA_COMPLETE_SCENE;
    cfg.clip_policy = policy;
    ooa_decoder* d{};
    CHECK(api.decoder_create(&cfg, &d) == OOA_OK);
    auto reference = decode(d, 0, bytes, policy, Feed::units);
    api.decoder_destroy(d);
    cfg.input_mode = OOA_BYTE_STREAM;
    CHECK(api.decoder_create(&cfg, &d) == OOA_OK);
    for (const auto feed : {Feed::whole, Feed::single, Feed::random}) {
        if (feed != Feed::whole) CHECK(api.decoder_reset(d, ++cfg.epoch) == OOA_OK);
        CHECK(decode(d, cfg.epoch, bytes, policy, feed) == reference);
    }
    api.decoder_destroy(d);
    return reference;
}

// Keep the first frame and a borrowed view across an error in AU 2, a full
// replay and decoder destruction. A rejected push must not advance the input.
void recovery(const Bytes& bytes, const Pcm& reference, uint32_t stage) {
    auto cfg = view<ooa_decoder_config>();
    cfg.intent = OOA_COMPLETE_SCENE;
    ooa_decoder* decoder{};
    CHECK(api.decoder_create(&cfg, &decoder) == OOA_OK);
    auto input = view<ooa_input>();
    input.byte_count = bytes.size() / count;
    input.bytes = bytes.data();
    uint64_t used{};
    CHECK(api.decoder_push(decoder, &input, &used) == OOA_OK && used == input.byte_count);
    ooa_frame* first{};
    CHECK(api.decoder_receive(decoder, &first) == OOA_CONFIG_CHANGED && !first);
    auto config = view<ooa_stream_config>();
    CHECK(api.decoder_pending_config(decoder, &config) == OOA_OK);
    CHECK(api.decoder_accept_config(decoder, config.config_id, 0) == OOA_OK);
    CHECK(api.decoder_receive(decoder, &first) == OOA_OK && first);
    auto held = view<ooa_signal_view>();
    CHECK(api.frame_signal(first, 0, &held) == OOA_OK && held.sample_count == au && held.sample_stride == 1);

    Bytes bad(bytes.begin() + input.byte_count, bytes.begin() + 2 * input.byte_count);
    if (stage == OOA_STAGE_INPUT) {
        // TS 102 366 F.2 permits six time groups, eight programmes and
        // nine syncframes of at most 2048 words per programme.
        bad.resize(6 * 8 * 9 * 4096 + 1);
    } else if (stage == OOA_STAGE_BINDING) {
        // The trim element starts 82 bits into this fixture's OAMD payload.
        // Set a reserved bit after warp_mode and keep the syncframe CRC valid.
        eac3_fixture::write(bad, 3157 + 82 + 2, 2, 1);
        eac3_fixture::update_crc(bad);
    } else {
        bad.back() ^= 1; // CRC failure in the base decoder.
    }
    input.bytes = bad.data();
    input.byte_count = bad.size();
    ooa_status expected = OOA_LIMIT_EXCEEDED;
    if (stage == OOA_STAGE_INPUT) {
        CHECK(api.decoder_push(decoder, &input, &used) == expected && !used);
    } else {
        CHECK(api.decoder_push(decoder, &input, &used) == OOA_OK && used == bad.size());
        expected = stage == OOA_STAGE_BINDING ? OOA_BINDING_UNRESOLVED : OOA_CORRUPT;
        ooa_frame* empty = first;
        CHECK(api.decoder_receive(decoder, &empty) == expected && !empty);
    }
    auto diag = view<ooa_diagnostic>();
    CHECK(api.decoder_diagnostic(decoder, &diag) == OOA_OK && diag.status == expected);
    CHECK(diag.stage == stage && diag.backend_known == (stage == OOA_STAGE_BASE));
    CHECK(diag.au_known && diag.access_unit == 1 && diag.byte_known && diag.source_byte_offset == bytes.size() / count);
    CHECK(api.decoder_push(decoder, &input, &used) == OOA_INVALID_STATE && !used);
    CHECK(api.decoder_reset(decoder, 1) == OOA_OK);
    CHECK(decode(decoder, 1, bytes, cfg.clip_policy, Feed::units) == reference);
    api.decoder_destroy(decoder);
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(first, &info) == OOA_OK && info.epoch == 0 && info.config_id == config.config_id);
    CHECK(std::equal(held.samples, held.samples + au, reference[0].begin()));
    api.frame_release(first);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2 && ooa_get_api(1, 5, sizeof(api), &api) == OOA_OK);
    std::ifstream input(argv[1], std::ios::binary);
    CHECK(input);
    const auto bytes = stream(Bytes{std::istreambuf_iterator<char>(input), {}});
    const auto unity = run(bytes, OOA_CLIP_ETSI_103420);
    const auto doubled = run(bytes, OOA_CLIP_ENCODED_DOWNMIX);
    for (const auto stage : {OOA_STAGE_INPUT, OOA_STAGE_BASE, OOA_STAGE_BINDING})
        recovery(bytes, doubled, stage);
    for (unsigned ch = 0; ch < 2; ++ch) {
        CHECK(*std::max_element(unity[ch].begin(), unity[ch].end()) > .01f);
        for (size_t n = 0; n < unity[ch].size(); ++n)
            CHECK(std::abs(doubled[ch][n] - 2.f * unity[ch][n]) <= 1e-6f);
    }
}

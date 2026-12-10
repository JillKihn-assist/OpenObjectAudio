// SPDX-License-Identifier: Apache-2.0
// Scalable channel elements as an encoder writes them (IAMF sections 3.6.2
// and Annex A2): a 7.1.4 source down-mixed in every temporal unit to 5.1.2,
// 3.1.2 and stereo with that unit's dmixp_mode and weight, each layer's
// channel group carried in 24-bit LPCM substreams, the mixed channels of a
// group with an output gain attenuated by it. Also a mono base layer under a
// stereo layer.
#pragma once

#include "iamf_stream.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

namespace iamf_scalable {

using iamf_fixture::Bytes;

// The 7.1.4 source in libiamf's output order, which is liboar's input order.
enum Channel : unsigned { L, R, C, LFE, Lss, Rss, Lrs, Rrs, Ltf, Rtf, Ltb, Rtb, channel_count };

// dmixp_mode 0 to 6 (section 3.9.3, 3 reserved): alpha and beta of S7to5,
// gamma of T4to2, delta of S5to3, and the offset of w_idx.
struct Mode {
    double alpha, beta, gamma, delta;
    int w_offset;
};
inline Mode mode(unsigned m) {
    static constexpr Mode modes[]{{1, 1, 0.707, 0.707, -1},    {0.707, 0.707, 0.707, 0.707, -1},
                                  {1, 0.866, 0.866, 0.866, -1}, {0, 0, 0, 0, 0},
                                  {1, 1, 0.707, 0.707, 1},      {0.707, 0.707, 0.707, 0.707, 1},
                                  {1, 0.866, 0.866, 0.866, 1}};
    return modes[m];
}
// w(k) from w_idx(k) (section 7.2.2).
inline double weight(int index) {
    static constexpr double w[]{0, 0.0179, 0.0391, 0.0658, 0.1038, 0.25, 0.3962, 0.4342, 0.4609, 0.4821, 0.5};
    return w[index];
}

constexpr unsigned frame = 480, element_id = 10, demixing_id = 50, recon_gain_id = 51;
constexpr double full_scale = 8388608.0; // 2^23

// The channels one unit carries, as the decoder receives them: L2/R2 (layer 1,
// stereo), Ltf3/Rtf3, C and LFE (layer 2, 3.1.2), L5/R5 (layer 3, 5.1.2),
// Lss/Rss and Ltf/Rtf (layer 4, 7.1.4).
struct Unit {
    unsigned mode{};
    int w_index{};
    std::array<std::vector<double>, channel_count> source;
    std::vector<double> l2, r2, ltf3, rtf3, c, lfe, l5, r5, lss, rss, ltf4, rtf4;
};

struct Options {
    std::vector<unsigned> modes{4, 5, 6, 4, 0, 1};
    std::int16_t stereo_gain_q78{}; // output_gain of layer 1 on L2 and R2
    std::int16_t top_gain_q78{};    // output_gain of layer 2 on Ltf3 and Rtf3
    // Recon gains of layer 4 for Lrs, Rrs, Ltb and Rtb, per unit.
    std::vector<std::array<std::uint8_t, 4>> recon_gains;
};

struct Stream {
    Bytes bytes;
    std::vector<Unit> units;
};

inline double source_sample(unsigned channel, std::int64_t n) {
    const double frequency = channel == LFE ? 50.0 : 220.0 + 97.0 * channel;
    return 0.2 * std::sin(2 * 3.141592653589793 * frequency * double(n) / 48000.0 + 0.3 * channel);
}

// What 24-bit LPCM carries of a value.
inline double carried(double x) {
    return double(std::clamp<std::int64_t>(std::llround(x * full_scale), -8388608, 8388607)) / full_scale;
}

// 24-bit little-endian LPCM of one or two interleaved channels.
inline Bytes pcm24(unsigned substream, const std::vector<const std::vector<double>*>& channels) {
    Bytes p;
    for (unsigned n = 0; n < frame; ++n)
        for (const auto* ch : channels) {
            const auto v = static_cast<std::uint32_t>(std::llround((*ch)[n] * full_scale));
            for (int b = 0; b < 3; ++b) p.push_back(static_cast<std::uint8_t>(v >> (8 * b)));
        }
    return iamf_fixture::audio_frame_obu(substream, p);
}

// Layers stereo, 3.1.2, 5.1.2 and 7.1.4 of one element on substreams 0 to 6:
// (L2/R2), (Ltf3/Rtf3) C LFE, (L5/R5), (Lss/Rss) (Ltf/Rtf), coupled pairs
// first within each group, surround before top (section 3.6.2).
inline Stream chain(const Options& o) {
    using namespace iamf_fixture;
    Stream s;
    auto& out = s.bytes;
    append(out, ia_sequence_header());
    append(out, lpcm_codec_config(1, frame, 24));
    const bool recon = !o.recon_gains.empty();
    append(out, layered_channel_element(element_id, 1, {0, 1, 2, 3, 4, 5, 6},
                                        {{1, 1, 1, o.stereo_gain_q78 ? 0x30u : 0u, o.stereo_gain_q78},
                                         {8, 3, 1, o.top_gain_q78 ? 0x03u : 0u, o.top_gain_q78},
                                         {3, 1, 1},
                                         {7, 2, 2, 0, 0, recon}},
                                        ScalableParameters{demixing_id, 48000, frame, 0, 0,
                                                           recon ? std::optional<unsigned>(recon_gain_id) : std::nullopt}));
    append(out, mix_presentation_obu(100, 48000, {{element_id, 30, 0, {}, {}}}, 31));
    const double f1 = std::pow(10.0, o.stereo_gain_q78 / 256.0 / 20), f2 = std::pow(10.0, o.top_gain_q78 / 256.0 / 20);
    int w_index = 0;
    for (std::size_t k = 0; k < o.modes.size(); ++k) {
        Unit u;
        u.mode = o.modes[k];
        const auto m = mode(u.mode);
        u.w_index = w_index = std::clamp(w_index + m.w_offset, 0, 10);
        const double w = weight(u.w_index);
        for (unsigned ch = 0; ch < channel_count; ++ch)
            for (unsigned n = 0; n < frame; ++n)
                u.source[ch].push_back(source_sample(ch, std::int64_t(k) * frame + n));
        for (unsigned n = 0; n < frame; ++n) {
            const auto& x = u.source;
            // S7to5, T4to2, S5to3, T2toTF2 and S3to2 (Annex A2.2).
            const double ls5 = m.alpha * x[Lss][n] + m.beta * x[Lrs][n], rs5 = m.alpha * x[Rss][n] + m.beta * x[Rrs][n];
            const double ltf2 = x[Ltf][n] + m.gamma * x[Ltb][n], rtf2 = x[Rtf][n] + m.gamma * x[Rtb][n];
            const double l3 = x[L][n] + m.delta * ls5, r3 = x[R][n] + m.delta * rs5;
            const double ltf3 = ltf2 + w * m.delta * ls5, rtf3 = rtf2 + w * m.delta * rs5;
            u.l2.push_back(carried((l3 + 0.707 * x[C][n]) / f1));
            u.r2.push_back(carried((r3 + 0.707 * x[C][n]) / f1));
            u.ltf3.push_back(carried(ltf3 / f2));
            u.rtf3.push_back(carried(rtf3 / f2));
            u.c.push_back(carried(x[C][n]));
            u.lfe.push_back(carried(x[LFE][n]));
            u.l5.push_back(carried(x[L][n]));
            u.r5.push_back(carried(x[R][n]));
            u.lss.push_back(carried(x[Lss][n]));
            u.rss.push_back(carried(x[Rss][n]));
            u.ltf4.push_back(carried(x[Ltf][n]));
            u.rtf4.push_back(carried(x[Rtf][n]));
        }
        append(out, obu(temporal_delimiter, {}));
        append(out, demixing_block(demixing_id, u.mode));
        if (recon) {
            const auto& g = o.recon_gains.at(k);
            append(out, recon_gain_block(recon_gain_id, {{(1u << 7) | (1u << 8) | (1u << 9) | (1u << 10),
                                                          {g[0], g[1], g[2], g[3]}}}));
        }
        append(out, pcm24(0, {&u.l2, &u.r2}));
        append(out, pcm24(1, {&u.ltf3, &u.rtf3}));
        append(out, pcm24(2, {&u.c}));
        append(out, pcm24(3, {&u.lfe}));
        append(out, pcm24(4, {&u.l5, &u.r5}));
        append(out, pcm24(5, {&u.lss, &u.rss}));
        append(out, pcm24(6, {&u.ltf4, &u.rtf4}));
        s.units.push_back(std::move(u));
    }
    return s;
}

using SourcePlanes = std::array<std::vector<double>, channel_count>;

struct SelectionStream {
    Bytes bytes;
    std::vector<SourcePlanes> source;
};

enum class SelectionSignal { side_rear, height };

// Each source is silent in both lower layers. With dmixp_mode 0, the side
// and rear pairs cancel in 5.1.4. The 7.1 layer discards the four top channels.
inline SelectionStream selection_stream(SelectionSignal signal, bool include_highest = true) {
    using namespace iamf_fixture;
    const bool side_rear = signal == SelectionSignal::side_rear;
    SelectionStream s;
    append(s.bytes, ia_sequence_header());
    append(s.bytes, lpcm_codec_config(1, frame, 24));
    std::vector<ChannelLayer> layers{{1, 1, 1}, side_rear ? ChannelLayer{4, 5, 3} : ChannelLayer{5, 4, 2}};
    std::vector<unsigned> substreams{0, 1, 2, 3, 4};
    if (side_rear) substreams.push_back(5);
    if (include_highest) {
        layers.push_back(side_rear ? ChannelLayer{7, 1, 1} : ChannelLayer{7, 2, 2});
        if (!side_rear) substreams.push_back(5);
        substreams.push_back(6);
    }
    append(s.bytes, layered_channel_element(element_id, 1, substreams, layers,
                                          ScalableParameters{demixing_id, 48000, frame, 0, 0, {}}));
    // Each layer contributes its loudness layout (IAMF 3.7).
    std::vector<unsigned> sound_systems{0, side_rear ? 3u : 8u};
    if (include_highest) sound_systems.push_back(9);
    append(s.bytes, mix_presentation_obu(100, 48000, {{element_id, 30, 0, {}, {}}}, 31, {}, sound_systems));
    const std::vector<double> zero(frame);
    for (unsigned k = 0; k < 3; ++k) {
        auto& source = s.source.emplace_back();
        for (auto& plane : source) plane.resize(frame);
        if (include_highest) {
            for (unsigned n = 0; n < frame; ++n) {
                const auto t = std::int64_t(k) * frame + n;
                if (side_rear) {
                    source[Lss][n] = carried(source_sample(Lss, t));
                    source[Rss][n] = carried(source_sample(Rss, t));
                    source[Lrs][n] = -source[Lss][n];
                    source[Rrs][n] = -source[Rss][n];
                } else {
                    for (const auto c : {Ltf, Rtf, Ltb, Rtb}) source[c][n] = carried(source_sample(c, t));
                }
            }
        }
        append(s.bytes, obu(temporal_delimiter, {}));
        append(s.bytes, demixing_block(demixing_id, 0));
        append(s.bytes, pcm24(0, {&zero, &zero}));
        append(s.bytes, pcm24(1, {&zero, &zero}));
        append(s.bytes, pcm24(2, {&zero, &zero}));
        if (side_rear) {
            append(s.bytes, pcm24(3, {&zero, &zero}));
            append(s.bytes, pcm24(4, {&zero}));
            append(s.bytes, pcm24(5, {&zero}));
            if (include_highest) append(s.bytes, pcm24(6, {&source[Lss], &source[Rss]}));
        } else {
            append(s.bytes, pcm24(3, {&zero}));
            append(s.bytes, pcm24(4, {&zero}));
            if (include_highest) {
                append(s.bytes, pcm24(5, {&source[Ltf], &source[Rtf]}));
                append(s.bytes, pcm24(6, {&source[Ltb], &source[Rtb]}));
            }
        }
    }
    return s;
}

// A mono base layer (Mono = (L2 + R2) / 2, section A2.2) under a stereo layer
// that adds L2 (section 3.6.2): substream 0 the mono, substream 1 L2. In each
// unit `l2` and `mono` hold what the decoder receives.
struct MonoStream {
    Bytes bytes;
    std::vector<std::vector<double>> mono, l2, r2;
};
inline MonoStream mono_and_stereo(unsigned units) {
    using namespace iamf_fixture;
    MonoStream s;
    append(s.bytes, ia_sequence_header());
    append(s.bytes, lpcm_codec_config(1, frame, 24));
    append(s.bytes, layered_channel_element(element_id, 1, {0, 1}, {{0, 1, 0}, {1, 1, 0}}));
    append(s.bytes, mix_presentation_obu(100, 48000, {{element_id, 30, 0, {}, {}}}, 31));
    for (unsigned k = 0; k < units; ++k) {
        std::vector<double> mono, l2, r2;
        for (unsigned n = 0; n < frame; ++n) {
            const auto t = std::int64_t(k) * frame + n;
            const double l = source_sample(L, t), r = source_sample(R, t);
            mono.push_back(carried((l + r) / 2));
            l2.push_back(carried(l));
            r2.push_back(r);
        }
        append(s.bytes, obu(temporal_delimiter, {}));
        append(s.bytes, pcm24(0, {&mono}));
        append(s.bytes, pcm24(1, {&l2}));
        s.mono.push_back(std::move(mono));
        s.l2.push_back(std::move(l2));
        s.r2.push_back(std::move(r2));
    }
    return s;
}

} // namespace iamf_scalable

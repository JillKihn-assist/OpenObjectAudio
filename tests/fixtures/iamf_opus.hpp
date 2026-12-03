// SPDX-License-Identifier: Apache-2.0
// Opus IAMF streams encoded with the pinned libopus for the Opus tests: one
// channel element (mono or stereo, one substream) whose audio frames carry
// the encoder's lookahead as start trims (pre_skip, IAMF section 3.13.1) and
// the padding after the source as the end trim of the last frame. Also the
// decoding both Opus tests share: IamfReader from the start or after a seek,
// and libopus fed the same packets.
#pragma once

#include "iamf_mp4.hpp"
#include "ooa/iamf_mp4.hpp"
#include "ooa/iamf_reader.hpp"

#include <opus/opus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace iamf_opus_fixture {

using iamf_fixture::Bytes;
constexpr std::uint32_t rate = 48000;

enum class Mode { silk, hybrid, celt };

inline const char* name(Mode mode) { return mode == Mode::silk ? "SILK" : mode == Mode::hybrid ? "hybrid" : "CELT"; }

// The coding mode of a packet, from its TOC byte (RFC 6716 section 3.1).
inline Mode packet_mode(const Bytes& packet) {
    const unsigned config = packet.at(0) >> 3;
    return config < 12 ? Mode::silk : config < 16 ? Mode::hybrid : Mode::celt;
}

// The encoder is held to one mode with libopus's OPUS_SET_FORCE_MODE
// (src/opus_private.h), so every stream exercises the decoder path it names.
constexpr int force_mode_request = 11002;
constexpr int force_mode(Mode mode) { return mode == Mode::silk ? 1000 : mode == Mode::hybrid ? 1001 : 1002; }

struct Settings {
    const char* label;
    Mode mode;
    unsigned frame;    // Samples per frame at 48 kHz.
    unsigned channels; // 1 or 2: one substream, coupled for stereo.
    opus_int32 bitrate;
    int application = OPUS_APPLICATION_AUDIO;
};

// Every coding mode, with the frame sizes each allows, mono and stereo: 2.5
// and 5 ms frames are shorter than the 312-sample pre-skip, 40 and 60 ms
// frames are packets of several Opus frames, and the restricted low-delay
// application has a shorter lookahead.
inline const std::vector<Settings>& streams() {
    static const std::vector<Settings> all{
        {"CELT 20 ms stereo", Mode::celt, 960, 2, 128000},
        {"CELT 2.5 ms mono", Mode::celt, 120, 1, 64000},
        {"CELT 5 ms stereo low delay", Mode::celt, 240, 2, 96000, OPUS_APPLICATION_RESTRICTED_LOWDELAY},
        {"CELT 60 ms stereo", Mode::celt, 2880, 2, 96000},
        {"SILK 20 ms mono", Mode::silk, 960, 1, 32000, OPUS_APPLICATION_VOIP},
        {"SILK 40 ms stereo", Mode::silk, 1920, 2, 48000, OPUS_APPLICATION_VOIP},
        {"hybrid 10 ms mono", Mode::hybrid, 480, 1, 32000, OPUS_APPLICATION_VOIP},
        {"hybrid 20 ms stereo", Mode::hybrid, 960, 2, 64000, OPUS_APPLICATION_VOIP},
    };
    return all;
}

// Tones for CELT; for SILK and hybrid a voiced sound: harmonics of a gliding
// pitch under a syllable envelope, with a little noise. The second channel is
// a different sound, so a swap or mix of channels shows.
inline float signal(Mode mode, unsigned channel, std::size_t n) {
    constexpr double pi = 3.141592653589793;
    const double t = double(n) / rate;
    if (mode == Mode::celt) {
        const double f = channel ? 523.25 : 440.0;
        return static_cast<float>((channel ? -0.3 : 0.4) * std::sin(2 * pi * f * t));
    }
    // Pitch 110-170 Hz (first channel) or 180-260 Hz, phase from the integral of the glide.
    const double base = channel ? 220.0 : 140.0, depth = channel ? 40.0 : 30.0, glide = channel ? 1.3 : 0.9;
    const double phase = 2 * pi * (base * t - depth / (2 * pi * glide) * std::cos(2 * pi * glide * t));
    double voiced = 0;
    for (int k = 1; k <= 24; ++k) voiced += std::sin(k * phase) / k * std::exp(-0.08 * k);
    const double envelope = 0.5 + 0.5 * std::sin(2 * pi * 3.0 * t + channel);
    std::uint32_t seed = static_cast<std::uint32_t>(n * 2654435761u + channel * 40503u);
    seed ^= seed >> 13;
    seed *= 0x5bd1e995u;
    seed ^= seed >> 15;
    const double noise = (double(seed & 0xffff) / 32768.0 - 1.0) * 0.01;
    return static_cast<float>(0.25 * envelope * voiced + noise);
}

struct Encoded {
    Settings settings;
    iamf_mp4_fixture::Sequence sequence; // Descriptors and temporal units.
    std::vector<Bytes> packets;          // The Opus packets of the units, in order.
    std::vector<float> source;           // Interleaved, the encoder's input before padding.
    unsigned pre_skip{}, trim_end{};
    std::int16_t roll{};

    std::size_t frames() const { return packets.size(); }
    // Start trim of frame f: the part of the pre-skip inside it.
    unsigned trim_start(std::size_t f) const {
        const auto start = f * settings.frame;
        return start >= pre_skip ? 0u : static_cast<unsigned>(std::min<std::size_t>(settings.frame, pre_skip - start));
    }
    unsigned trim_end_of(std::size_t f) const { return f + 1 == frames() ? trim_end : 0u; }
};

inline Bytes opus_codec_config(unsigned frame, std::int16_t roll, unsigned pre_skip) {
    using namespace iamf_fixture;
    Bytes p;
    leb128(p, 1);
    tag(p, "Opus");
    leb128(p, frame);
    be16(p, static_cast<std::uint16_t>(roll));
    // OpusSpecific (section 3.13.1): the Ogg Opus ID header without its magic, big-endian.
    // Output Channel Count is 2 whatever the substream holds (mono or coupled
    // stereo, from the audio element and each packet's TOC).
    p.push_back(1); // version
    p.push_back(2); // output_channel_count
    be16(p, pre_skip);
    be32(p, rate);  // input_sample_rate
    be16(p, 0);     // output_gain
    p.push_back(0); // channel_mapping_family
    return obu(codec_config, p);
}

inline Bytes audio_frame(const Bytes& packet, unsigned trim_end, unsigned trim_start) {
    using namespace iamf_fixture;
    if (!trim_end && !trim_start) return obu(6, packet); // substream 0
    Bytes inner;
    leb128(inner, trim_end);
    leb128(inner, trim_start);
    append(inner, packet);
    Bytes out{static_cast<std::uint8_t>(obu_type_byte(6) | 0x02)};
    leb128(out, inner.size());
    append(out, inner);
    return out;
}

// `samples` of source per channel in frames of s.frame; mix presentation 1
// renders the element.
inline Encoded encode(const Settings& s, std::size_t samples) {
    using namespace iamf_fixture;
    int error = 0;
    auto* encoder = opus_encoder_create(rate, static_cast<int>(s.channels), s.application, &error);
    if (error != OPUS_OK || !encoder) throw std::runtime_error("opus_encoder_create failed");
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(s.bitrate));
    opus_encoder_ctl(encoder, force_mode_request, force_mode(s.mode));
    // SILK codes up to wideband; hybrid needs super-wideband or fullband.
    if (s.mode == Mode::silk) opus_encoder_ctl(encoder, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    if (s.mode == Mode::hybrid) opus_encoder_ctl(encoder, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND));
    if (s.mode != Mode::celt) opus_encoder_ctl(encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_int32 lookahead = 0;
    opus_encoder_ctl(encoder, OPUS_GET_LOOKAHEAD(&lookahead));
    Encoded e;
    e.settings = s;
    e.pre_skip = static_cast<unsigned>(lookahead);
    e.roll = static_cast<std::int16_t>(-static_cast<int>((3840 + s.frame - 1) / s.frame)); // section 3.5
    for (std::size_t n = 0; n < samples; ++n)
        for (unsigned c = 0; c < s.channels; ++c) e.source.push_back(signal(s.mode, c, n));
    const std::size_t frames = (samples + e.pre_skip + s.frame - 1) / s.frame;
    e.trim_end = static_cast<unsigned>(frames * s.frame - e.pre_skip - samples);
    std::vector<float> input(e.source);
    input.resize(frames * s.frame * s.channels, 0.0f);
    append(e.sequence.descriptors, ia_sequence_header());
    append(e.sequence.descriptors, opus_codec_config(s.frame, e.roll, e.pre_skip));
    append(e.sequence.descriptors, channel_element(20, 1, {0}, s.channels == 2 ? 1 : 0, s.channels == 2 ? 1 : 0));
    append(e.sequence.descriptors, mix_presentation_obu(1, rate, {{20, 31, 0, {}, {}}}, 32, {{"en-us", "opus"}}));
    for (std::size_t f = 0; f < frames; ++f) {
        Bytes packet(4000);
        const auto size = opus_encode_float(encoder, input.data() + f * s.frame * s.channels, static_cast<int>(s.frame),
                                            packet.data(), static_cast<opus_int32>(packet.size()));
        if (size <= 0) throw std::runtime_error("opus_encode_float failed");
        packet.resize(static_cast<std::size_t>(size));
        e.packets.push_back(std::move(packet));
        const unsigned end = f + 1 == frames ? e.trim_end : 0, start = e.trim_start(f);
        if (start + end > s.frame) throw std::runtime_error("trims exceed a frame");
        e.sequence.units.push_back(audio_frame(e.packets.back(), end, start));
        e.sequence.durations.push_back(s.frame - end);
    }
    opus_encoder_destroy(encoder);
    return e;
}

inline void require(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

inline std::vector<ooa::IamfFrame> decode(const Bytes& sequence, std::int64_t start_sample = 0) {
    ooa::IamfReader reader({.mix_presentation_id = 1, .start_sample = start_sample});
    const auto pushed = reader.push(sequence);
    require(pushed == ooa::IamfStatus::ok || pushed == ooa::IamfStatus::need_input, "push failed");
    const auto finished = reader.finish();
    if (finished != ooa::IamfStatus::ok && finished != ooa::IamfStatus::end_of_stream)
        throw std::runtime_error("decode: " + reader.diagnostic().message);
    std::vector<ooa::IamfFrame> out;
    while (auto f = reader.pop()) out.push_back(std::move(*f));
    return out;
}

// Samples [from, to) of a frame, interleaved.
inline void interleave(const ooa::IamfFrame& f, std::size_t from, std::size_t to, std::vector<float>& out) {
    require(f.elements.size() == 1, "one element");
    for (auto n = from; n < to; ++n)
        for (const auto& plane : f.elements[0].planes) out.push_back(plane.samples[n]);
}

// The valid samples of every frame, interleaved.
inline std::vector<float> valid(const std::vector<ooa::IamfFrame>& frames) {
    std::vector<float> out;
    for (const auto& f : frames)
        interleave(f, f.info.codec_valid.begin.value_or(0), f.info.codec_valid.end.value_or(f.info.sample_count), out);
    return out;
}

// Seeks to presentation sample p (0 is the first sample after the pre-skip)
// as a host does: from the frame holding it, step back audio_roll_distance
// frames (none without pre-roll), decode from there with the start time of
// that frame, discard the frames before the target and the samples before p.
// `first` receives the first decoded frame, `starts` the output offset of each
// delivered frame.
inline std::vector<float> seek(const Encoded& e, std::size_t p, bool preroll, std::size_t& first,
                               std::vector<std::size_t>* starts = nullptr) {
    const auto frame = e.settings.frame;
    const std::size_t at = p + e.pre_skip, target = at / frame;
    first = preroll ? ooa::iamf_mp4_preroll_start(target, e.roll) : target;
    iamf_mp4_fixture::Sequence part{e.sequence.descriptors, {}, {}};
    for (auto f = first; f < e.frames(); ++f) part.units.push_back(e.sequence.units[f]);
    const auto frames = decode(part.raw(), static_cast<std::int64_t>(first * frame));
    require(frames.size() == e.frames() - first, "one frame per unit");
    std::vector<float> out;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& f = frames[i];
        require(f.info.start_sample == static_cast<std::int64_t>((first + i) * frame), "frame start");
        if (first + i < target) continue;
        std::size_t begin = f.info.codec_valid.begin.value_or(0);
        if (first + i == target) begin = std::max<std::size_t>(begin, at % frame);
        if (starts) starts->push_back(out.size());
        interleave(f, begin, f.info.codec_valid.end.value_or(f.info.sample_count), out);
    }
    return out;
}

// What a decoder delivers for the packets from frame `first` on, decoded in
// one call each, with the samples before presentation sample p (decode time
// p + pre_skip) and the end trim dropped.
template <typename DecodeFrame>
std::vector<float> trimmed(const Encoded& e, std::size_t first, std::size_t p, DecodeFrame&& decode_frame) {
    std::vector<float> out;
    for (auto f = first; f < e.frames(); ++f) decode_frame(e.packets[f], out);
    const auto channels = e.settings.channels;
    require(out.size() == (e.frames() - first) * e.settings.frame * channels, "one frame of samples per packet");
    out.erase(out.begin(),
              out.begin() + static_cast<std::ptrdiff_t>(channels * (p + e.pre_skip - first * e.settings.frame)));
    out.resize(out.size() - channels * e.trim_end);
    return out;
}

// A fresh libopus decoder fed the packets from frame `first` on, decoding to
// 16 bits as libiamf does.
inline std::vector<float> libopus(const Encoded& e, std::size_t first = 0, std::size_t p = 0) {
    const auto channels = e.settings.channels, frame = e.settings.frame;
    int error = 0;
    auto* decoder = opus_decoder_create(rate, static_cast<int>(channels), &error);
    require(error == OPUS_OK, "opus_decoder_create failed");
    std::vector<opus_int16> pcm(frame * channels);
    auto out = trimmed(e, first, p, [&](const Bytes& packet, std::vector<float>& to) {
        const auto n = opus_decode(decoder, packet.data(), static_cast<opus_int32>(packet.size()), pcm.data(),
                                   static_cast<int>(frame), 0);
        require(n == static_cast<int>(frame), "opus_decode failed");
        for (auto v : pcm) to.push_back(float(v) / 32768.0f);
    });
    opus_decoder_destroy(decoder);
    return out;
}

inline double error_energy(const std::vector<float>& a, const std::vector<float>& b, std::size_t from, std::size_t to,
                           std::ptrdiff_t lag = 0) {
    double sum = 0;
    for (auto i = from; i < to; ++i) {
        const auto j = static_cast<std::ptrdiff_t>(i) + lag;
        const double x = j >= 0 && std::size_t(j) < a.size() ? a[std::size_t(j)] : 0.0;
        sum += (x - b[i]) * (x - b[i]);
    }
    return sum;
}

// Signal to error ratio of `actual` against `reference` over [from, to), with
// the reference shifted by `lag` samples (interleaved positions).
inline double snr_db(const std::vector<float>& reference, const std::vector<float>& actual, std::size_t from,
                     std::size_t to, std::ptrdiff_t lag = 0) {
    double signal = 0;
    for (auto i = from; i < to; ++i) signal += double(reference[i]) * reference[i];
    const double error = error_energy(reference, actual, from, to, lag);
    return error == 0 ? INFINITY : 10 * std::log10(signal / error);
}

} // namespace iamf_opus_fixture

#include "fixtures/ffmpeg/dependent_frame.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/ooa_eac3.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <array>
#include <cstdio>
#include <map>
#include <stdexcept>

namespace {

using Bytes = std::vector<uint8_t>;
using Planes = std::map<AVChannel, std::vector<float>>;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Decoder {
    AVCodecContext* ctx = avcodec_alloc_context3(avcodec_find_decoder(AV_CODEC_ID_EAC3));
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();

    Decoder() = default;
    Decoder(const Decoder&) = delete;
    ~Decoder() { av_frame_free(&frame); av_packet_free(&packet); avcodec_free_context(&ctx); }

    int read(const Bytes& independent, const Bytes& dependent, bool observe,
             const char* downmix = nullptr,
             OOAEC3ObserverV1 observer = [](void*, const OOAEC3RegionV1*) { return 0; }) {
        require(ctx && packet && frame, "allocate decoder");
        ctx->err_recognition = AV_EF_CRCCHECK | AV_EF_EXPLODE;
        if (downmix)
            require(av_opt_set(ctx->priv_data, "downmix", downmix, 0) == 0, "set downmix");
        require(avcodec_open2(ctx, ctx->codec, nullptr) == 0, "open E-AC-3");
        if (observe)
            require(ooa_eac3_set_observer_v1(ctx, observer, nullptr) == 0, "set observer");
        av_packet_unref(packet);
        av_frame_unref(frame);
        require(av_new_packet(packet, static_cast<int>(independent.size() + dependent.size())) == 0,
                "allocate access unit");
        auto* next = std::copy(independent.begin(), independent.end(), packet->data);
        std::copy(dependent.begin(), dependent.end(), next);
        const int sent = avcodec_send_packet(ctx, packet);
        return sent < 0 ? sent : avcodec_receive_frame(ctx, frame);
    }
};

Planes samples(const Decoder& d, int sample_count) {
    const auto* f = d.frame;
    require(f->decode_error_flags == 0 && f->format == AV_SAMPLE_FMT_FLTP &&
            f->nb_samples == sample_count && f->ch_layout.order == AV_CHANNEL_ORDER_NATIVE,
            "native-order PCM at the coded block length");
    Planes planes;
    for (int i = 0; i < f->ch_layout.nb_channels; ++i) {
        const auto id = av_channel_layout_channel_from_index(&f->ch_layout, i);
        const auto* pcm = reinterpret_cast<const float*>(f->extended_data[i]);
        require(std::any_of(pcm, pcm + f->nb_samples, [](float v) { return v != 0; }),
                "empty channel plane");
        planes[id].assign(pcm, pcm + f->nb_samples);
    }
    return planes;
}

Planes decode(const Bytes& independent, const Bytes& dependent = {}, bool observe = false,
              const char* downmix = nullptr) {
    Decoder d;
    require(d.read(independent, dependent, observe, downmix) == 0, "decode one access unit");
    return samples(d, 256);
}

using eac3_fixture::channel_frame;

void check_routes(const Bytes& base, const Bytes& dep, const Planes& expected) {
    for (bool observe : {false, true})
        require(decode(base, dep, observe) == expected, "channel identities or PCM differ");
}

void default_maps() {
    const auto base = channel_frame(7, true, 2048);
    const auto independent = decode(base);
    for (unsigned acmod = 0; acmod < 8; ++acmod) {
        for (bool lfe : {false, true}) {
            auto expected = independent;
            for (const auto& [id, pcm] : decode(channel_frame(acmod, lfe, 8192)))
                expected[id] = pcm;
            check_routes(base, channel_frame(acmod, lfe, 8192, true), expected);
        }
    }
}

void custom_locations() {
    // Table E.1.4 in transmitted bit order, with each pair in coded order.
    const std::array<std::vector<AVChannel>, 16> locations{{
        {AV_CHAN_FRONT_LEFT}, {AV_CHAN_FRONT_CENTER}, {AV_CHAN_FRONT_RIGHT},
        {AV_CHAN_SIDE_LEFT}, {AV_CHAN_SIDE_RIGHT},
        {AV_CHAN_FRONT_LEFT_OF_CENTER, AV_CHAN_FRONT_RIGHT_OF_CENTER},
        {AV_CHAN_BACK_LEFT, AV_CHAN_BACK_RIGHT}, {AV_CHAN_BACK_CENTER}, {AV_CHAN_TOP_CENTER},
        {AV_CHAN_SURROUND_DIRECT_LEFT, AV_CHAN_SURROUND_DIRECT_RIGHT},
        {AV_CHAN_WIDE_LEFT, AV_CHAN_WIDE_RIGHT}, {AV_CHAN_TOP_FRONT_LEFT, AV_CHAN_TOP_FRONT_RIGHT},
        {AV_CHAN_TOP_FRONT_CENTER}, {AV_CHAN_TOP_SURROUND_LEFT, AV_CHAN_TOP_SURROUND_RIGHT},
        {AV_CHAN_LOW_FREQUENCY_2}, {AV_CHAN_LOW_FREQUENCY}
    }};
    const auto base = channel_frame(1, false, 2048);
    const auto independent = decode(base);
    const auto stereo = decode(channel_frame(2, false, 8192));
    const auto& left = stereo.at(AV_CHAN_FRONT_LEFT);
    const auto& right = stereo.at(AV_CHAN_FRONT_RIGHT);
    require(left != right && left != independent.at(AV_CHAN_FRONT_CENTER), "distinct reference signals");
    for (unsigned bit = 0; bit < locations.size(); ++bit) {
        const auto& ids = locations[bit];
        const bool pair = ids.size() == 2;
        auto expected = independent;
        expected[ids[0]] = left;
        if (pair) expected[ids[1]] = right;
        check_routes(base, channel_frame(pair ? 2 : 1, false, 8192, true, 1u << (15 - bit)), expected);
    }
}

void multichannel_permutations() {
    const auto base = channel_frame(7, true, 2048);
    const auto independent = decode(base);
    for (unsigned acmod : {6u, 7u}) {
        const auto reference = decode(channel_frame(acmod, true, 8192));
        auto expected = independent;
        for (const auto& [id, pcm] : reference) expected[id] = pcm;
        const uint16_t canonical = acmod == 6 ? 0xb801 : 0xf801;
        check_routes(base, channel_frame(acmod, true, 8192, true, canonical), expected);
    }
    // Lrs/Rrs, Vhl/Vhr, LFE2, LFE assign six coded inputs to five new positions and one replacement.
    const auto source = decode(channel_frame(7, true, 8192));
    auto expected = independent;
    expected[AV_CHAN_BACK_LEFT] = source.at(AV_CHAN_FRONT_LEFT);
    expected[AV_CHAN_BACK_RIGHT] = source.at(AV_CHAN_FRONT_CENTER);
    expected[AV_CHAN_TOP_FRONT_LEFT] = source.at(AV_CHAN_FRONT_RIGHT);
    expected[AV_CHAN_TOP_FRONT_RIGHT] = source.at(AV_CHAN_SIDE_LEFT);
    expected[AV_CHAN_LOW_FREQUENCY_2] = source.at(AV_CHAN_SIDE_RIGHT);
    expected[AV_CHAN_LOW_FREQUENCY] = source.at(AV_CHAN_LOW_FREQUENCY);
    check_routes(base, channel_frame(7, true, 8192, true, 0x0213), expected);
}

void channel_counts_and_downmix() {
    const auto base = channel_frame(7, true, 2048);
    for (bool observe : {false, true}) {
        for (uint16_t map : {0x0000, 0x0200}) {
            Decoder decoder;
            const int status = decoder.read(base, channel_frame(1, false, 8192, true, map), observe);
            require(observe ? status == AVERROR_INVALIDDATA : status < 0,
                    "chanmap count must match coded channels");
        }
        const auto dep = channel_frame(7, true, 8192, true, 0x0213);
        for (const auto* mix : {"mono", "stereo"})
            require(decode(base, dep, observe, mix) == decode(base, {}, observe, mix),
                    "independent compatibility downmix");
    }
}

void parsed_headers() {
    const auto read = [](const Bytes& frame) {
        OOAEC3HeaderV1 result{};
        require(ooa_eac3_parse_header_v1(frame.data(), static_cast<int>(frame.size()), &result) == 0,
                "read complete E-AC-3 BSI");
        return result;
    };
    const auto independent = read(eac3_fixture::mono_frame(6, false, false).bytes);
    require(independent.stream_type == 0 && independent.substream_id == 0 &&
            independent.acmod == 1 && independent.lfe_on == 0 &&
            independent.sample_rate == 48000 && independent.num_blocks == 6 &&
            !independent.channel_map_present && !independent.channel_map && !independent.parser_detail,
            "independent six-block header");

    const auto implicit = read(channel_frame(6, true, 8192, true));
    const auto custom = read(channel_frame(6, true, 8192, true, 0xb801));
    require(implicit.stream_type == 1 && implicit.substream_id == 0 && implicit.acmod == 6 &&
            implicit.lfe_on == 1 && implicit.num_blocks == 1 && !implicit.channel_map_present &&
            implicit.channel_map == 0xb801 && custom.channel_map_present &&
            custom.channel_map == implicit.channel_map, "transmitted and effective dependent maps");

    OOAEC3HeaderV1 bad{};
    const auto invalid = channel_frame(1, false, 8192, true, 0x0200);
    require(ooa_eac3_parse_header_v1(invalid.data(), static_cast<int>(invalid.size()), &bad) ==
            AVERROR_INVALIDDATA && bad.parser_detail == -0x7030c0a, "original channel-map diagnostic");
    const auto complete = channel_frame(1, false, 8192);
    require(ooa_eac3_parse_header_v1(complete.data(), static_cast<int>(complete.size()) - 2, &bad) ==
            AVERROR_INVALIDDATA && !bad.parser_detail, "declared frame size differs from input length");
}

void programme_gain() {
    std::array<eac3_fixture::ProgrammeGain, 2> words{};
    words[1].dialnorm = 25;
    const auto reference = decode(channel_frame(0, false, 8192));
    const auto check = [&](int target, bool heavy, std::array<float, 2> scales) {
        Decoder decoder;
        require(av_opt_set_int(decoder.ctx->priv_data, "target_level", target, 0) == 0 &&
                av_opt_set_int(decoder.ctx->priv_data, "heavy_compr", heavy, 0) == 0,
                "configure programme gains");
        const auto frame = channel_frame(0, false, 8192, false, std::nullopt, words);
        require(decoder.read(frame, {}, true) == 0 && !decoder.frame->decode_error_flags,
                "decode programme gains");
        for (int ch = 0; ch < 2; ++ch) {
            const auto& original = reference.at(ch == 0 ? AV_CHAN_FRONT_LEFT : AV_CHAN_FRONT_RIGHT);
            const auto* pcm = reinterpret_cast<const float*>(decoder.frame->extended_data[ch]);
            for (std::size_t n = 0; n < original.size(); ++n)
                require(pcm[n] == original[n] * scales[ch], "incorrect programme gain");
        }
    };
    check(-31, false, {1.0f, 0.5f});
    words[0].dynrng = 0xe0; // half
    words[1].dynrng = 0x20; // double
    check(0, false, {0.5f, 2.0f});
    words[0].compr = 0xe0;  // quarter
    words[1].compr = 0xf0;  // half
    check(0, true, {0.25f, 0.5f});
    words[1].compr.reset();
    check(0, true, {0.25f, 2.0f});
}

void native_stereo_history() {
    Decoder stereo, left, right;
    for (unsigned frame = 0; frame < 4; ++frame) {
        const bool short_left = frame == 2;
        const auto both = channel_frame(2, false, 4096, false, {}, {},
                                        {.short_transform_mask = short_left ? 2u : 0u});
        const auto l = channel_frame(1, false, 4096, false, {}, {},
                                     {.short_transform_mask = short_left ? 1u : 0u});
        const auto r = channel_frame(1, false, 4608);
        require(stereo.read(both, {}, true) == 0 && left.read(l, {}, true) == 0 &&
                right.read(r, {}, true) == 0, "decode separate stereo analysis windows");
        const auto pcm = samples(stereo, 256);
        require(pcm.at(AV_CHAN_FRONT_LEFT) == samples(left, 256).at(AV_CHAN_FRONT_CENTER) &&
                pcm.at(AV_CHAN_FRONT_RIGHT) == samples(right, 256).at(AV_CHAN_FRONT_CENTER),
                "native stereo overlap must match each isolated source");
    }
}

void extended_programme_history() {
    using eac3_fixture::ChannelCoding;
    using eac3_fixture::ProgrammeGain;
    const std::array<std::optional<uint8_t>, 2> main_updates{0, 0};
    const ChannelCoding base_coding{.later_dynrng = main_updates};
    for (bool heavy : {false, true}) {
        Decoder whole, primary_reference, surround_reference;
        for (auto* d : {&whole, &primary_reference, &surround_reference}) {
            require(av_opt_set_int(d->ctx->priv_data, "heavy_compr", heavy, 0) == 0 &&
                    av_opt_set_double(d->ctx->priv_data, "drc_scale", 0.75, 0) == 0,
                    "set programme compression");
        }
        for (int frame = 0; frame < 4; ++frame) {
            const uint8_t word = frame % 2 ? 0x2d : 0xe0;
            const std::array<std::optional<uint8_t>, 2> updates{word, std::nullopt};
            const ChannelCoding control{.later_dynrng = updates};
            const ChannelCoding switched{.later_dynrng = updates, .short_transform_mask = 2};
            const std::array<ProgrammeGain, 2> unity{{{31, 0, 0}, {}}};
            const std::array<ProgrammeGain, 2> selected{{{31, word, 0xd2}, {}}};
            const auto base = channel_frame(7, true, 2048, false, {}, unity, base_coding);
            const auto extension = channel_frame(2, false, 8192, true, 0x0200, selected, switched);
            const auto primary = channel_frame(7, true, 2048, false, {}, selected, control);
            const auto surrounds = channel_frame(2, false, 8192, false, {}, selected, switched);
            require(whole.read(base, extension, true) == 0 &&
                    primary_reference.read(primary, {}, true) == 0 &&
                    surround_reference.read(surrounds, {}, true) == 0,
                    "decode three-block presentation and gain-matched sources");
            auto expected = samples(primary_reference, 768);
            const auto stereo = samples(surround_reference, 768);
            expected[AV_CHAN_BACK_LEFT] = stereo.at(AV_CHAN_FRONT_LEFT);
            expected[AV_CHAN_BACK_RIGHT] = stereo.at(AV_CHAN_FRONT_RIGHT);
            require(samples(whole, 768) == expected,
                    "extended gain and overlap on each retained and added plane");
        }
    }
}

void compatibility_noise() {
    using eac3_fixture::ChannelCoding;
    const ChannelCoding noisy{.dither_only = true};
    const ChannelCoding extension_coding{.short_transform_mask = 2, .dither_only = true};
    const auto base = channel_frame(7, true, 0, false, {}, {}, noisy);
    const auto dep = channel_frame(2, false, 0, true, 0x0200, {}, extension_coding);
    for (const auto* mix : {"mono", "stereo"}) {
        for (bool seed_from_frame : {false, true}) {
            Decoder single, paired;
            for (auto* d : {&single, &paired})
                require(av_opt_set_int(d->ctx->priv_data, "cons_noisegen", seed_from_frame, 0) == 0,
                        "set dither seed strategy");
            for (int frame = 0; frame < 3; ++frame) {
                require(single.read(base, {}, true, mix) == 0 && paired.read(base, dep, true, mix) == 0 &&
                        samples(single, 256) == samples(paired, 256), "independent compatibility audio history");
            }
        }
    }
}

void dependent_transaction() {
    const auto base = channel_frame(7, true, 2048);
    auto dependent = channel_frame(2, false, 8192, true, 0x0200);
    dependent.back() ^= 1; // Preserve all BSI and audio fields, corrupt only the CRC.
    Decoder decoder;
    require(decoder.read(base, dependent, true) == AVERROR_INVALIDDATA &&
            decoder.frame->nb_samples == 0, "complete dependent validation before publishing PCM");
    Decoder rejected;
    const auto with_skip = eac3_fixture::mono_frame(1, true, false, true);
    const auto reject_region = [](void*, const OOAEC3RegionV1* r) { return int(r->stream_type == 1); };
    require(rejected.read(base, with_skip.bytes, true, nullptr, reject_region) == AVERROR_EXTERNAL &&
            rejected.frame->nb_samples == 0, "abort actual dependent decode after gain lookahead");
}

} // namespace

int main() {
    try {
        default_maps();
        custom_locations();
        multichannel_permutations();
        channel_counts_and_downmix();
        parsed_headers();
        programme_gain();
        native_stereo_history();
        extended_programme_history();
        compatibility_noise();
        dependent_transaction();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}

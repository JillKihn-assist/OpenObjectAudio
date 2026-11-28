// SPDX-License-Identifier: Apache-2.0
#include "fixtures/ffmpeg/dependent_frame.hpp"
#include "../src/cli/metadata.hpp"
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
}
#include <cstddef>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string_view>

static void write_frame(std::ostream &out, const std::vector<uint8_t> &bytes) {
    out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}

static void set_programme(std::vector<uint8_t> &bytes, unsigned id) {
    eac3_fixture::write(bytes, 18, 3, id);
    eac3_fixture::update_crc(bytes);
}

static void write_programmes(std::ostream &out) {
    // Equal coding and timing, with a distinct first mantissa in each programme.
    constexpr std::array mantissas{2048u, 8192u, 9216u, 10240u, 11264u, 12288u, 13312u, 16384u};
    const std::array<std::optional<uint8_t>, 2> extra{};
    for (auto blocks : {1, 2, 3, 1, 2, 3}) {
        for (std::size_t i = 0; i < mantissas.size(); ++i) {
            auto frame = eac3_fixture::channel_frame(1, false, mantissas[i], false, {}, {},
                                                      {std::span(extra).first(blocks - 1)});
            set_programme(frame, i);
            write_frame(out, frame);
        }
    }
}

static void write_multi_dependent(std::ostream &out, std::optional<unsigned> donor = {}) {
    struct Source {
        unsigned acmod;
        bool lfe;
        uint16_t map;
        unsigned mantissa;
    };
    // I1, then D0…D7. The first two dependents replace L/R; the others add positions.
    constexpr std::array sources{
        Source{7, true, 0, 2048},     Source{1, false, 0x8000, 6144}, Source{1, false, 0x2000, 7168},
        Source{2, false, 0x0200, 8192}, Source{2, false, 0x0400, 9216}, Source{1, false, 0x0100, 10240},
        Source{1, false, 0x0080, 11264}, Source{2, false, 0x0010, 12288}, Source{2, false, 0x0004, 13312},
    };
    const std::array<std::optional<uint8_t>, 2> extra{};
    for (unsigned group = 0; group < 4; ++group) {
        const auto encode = [&](unsigned index, bool multiplexed) {
            const auto &s = sources.at(index);
            const bool dependent = multiplexed && index > 0;
            return eac3_fixture::channel_frame(
                s.acmod, s.lfe, s.mantissa + group * 64, dependent, s.map, {},
                {.later_dynrng = extra,
                 .substream_id = multiplexed ? (dependent ? index - 1 : 1u) : 0u,
                 .last_dependent = index + 1 == sources.size()});
        };
        if (donor) {
            write_frame(out, encode(*donor, false));
            continue;
        }
        write_frame(out, eac3_fixture::channel_frame(1, false, 4096, false, {}, {}, {.later_dynrng = extra}));
        for (unsigned index = 0; index < sources.size(); ++index)
            write_frame(out, encode(index, true));
    }
}

static void write_motion(std::ostream &output) {
    ooa_api_v1 api{};
    cli::require(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api), "ooa_get_api");
    const float pcm[]{1, -1};
    const ooa_plane_desc plane{sizeof(plane), 7, pcm, 1};
    const ooa_motion motion{sizeof(motion), OOA_PHYSICAL_LINEAR, 0, 1, {{-1, 1, 0}, 0.25}, {{1, 1, 0}, 0.75}};
    auto object = cli::sized<ooa_element_desc>();
    object.kind = OOA_OBJECT;
    object.element_id = 3;
    object.signal_count = 1;
    object.signal_ids = &plane.signal_id;
    object.motions = {&motion, 1, sizeof(motion)};
    auto desc = cli::sized<ooa_frame_desc>();
    desc.sample_rate = 48000;
    desc.sample_count = 2;
    desc.planes = {&plane, 1, sizeof(plane)};
    desc.elements = {&object, 1, sizeof(object)};
    ooa_frame *f{};
    cli::require(api.frame_create(&desc, &f), "frame_create");
    std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(f, api.frame_release);
    auto info = cli::sized<ooa_frame_info>();
    cli::require(api.frame_info(f, &info), "frame_info");
    std::vector<cli::Plane> planes;
    output << cli::json::serialize(cli::frame_metadata(api, f, info, planes));
}

static void write_marker_prefixes(std::ostream &output) {
    ooa_api_v1 api{};
    cli::require(ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api), "ooa_get_api");
    auto config = cli::sized<ooa_decoder_config>();
    ooa_decoder *decoder{};
    cli::require(api.decoder_create(&config, &decoder), "decoder_create");
    std::unique_ptr<ooa_decoder, decltype(api.decoder_destroy)> session(decoder, api.decoder_destroy);
    const auto bytes = eac3_fixture::mono_frame(6, false, false).bytes;
    auto input = cli::sized<ooa_input>();
    input.bytes = bytes.data();
    input.byte_count = bytes.size();
    uint64_t consumed{};
    cli::require(api.decoder_push(decoder, &input, &consumed), "decoder_push");
    ooa_frame *f{};
    if (api.decoder_receive(decoder, &f) != OOA_CONFIG_CHANGED)
        throw std::runtime_error("missing initial decoder configuration");
    auto stream = cli::sized<ooa_stream_config>();
    cli::require(api.decoder_pending_config(decoder, &stream), "decoder_pending_config");
    cli::require(api.decoder_accept_config(decoder, stream.config_id, 0), "decoder_accept_config");
    cli::require(api.decoder_receive(decoder, &f), "decoder_receive");
    std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(f, api.frame_release);

    constexpr auto offset = offsetof(ooa_frame_info, eac3_extension_type_a);
    for (auto capacity : {offset, offset + sizeof(ooa_frame_info::eac3_extension_type_a)}) {
        auto info = cli::sized<ooa_frame_info>();
        info.struct_size = static_cast<uint32_t>(capacity);
        cli::require(api.frame_info(f, &info), "frame_info");
        std::vector<cli::Plane> planes;
        output << cli::json::serialize(cli::frame_metadata(api, f, info, planes)) << '\n';
    }
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const auto mode = std::string_view(argv[1]);
    if (mode == "programme-scene") {
        if (argc != 4) return 2;
        std::ifstream source(argv[3], std::ios::binary);
        std::vector<uint8_t> scene{std::istreambuf_iterator<char>(source), {}};
        if (scene.empty()) return 1;
        set_programme(scene, 1);
        std::ofstream out(argv[2], std::ios::binary);
        write_frame(out, scene);
        return out ? 0 : 1;
    }
    if (mode == "multi-dependent-donor") {
        if (argc != 4 || std::string_view(argv[3]).size() != 1 || argv[3][0] < '0' || argv[3][0] > '8') return 2;
        std::ofstream out(argv[2], std::ios::binary);
        write_multi_dependent(out, static_cast<unsigned>(argv[3][0] - '0'));
        return out ? 0 : 1;
    }
    if (argc != 3) return 2;
    if (mode == "wave") {
        AVFormatContext *input = nullptr;
        if (avformat_open_input(&input, argv[2], nullptr, nullptr) < 0) return 1;
        if (input->nb_streams != 1 || input->streams[0]->codecpar->codec_id != AV_CODEC_ID_PCM_F32LE) return 1;
        const auto &p = *input->streams[0]->codecpar;
        auto *packet = av_packet_alloc();
        uint64_t bytes = 0;
        int status;
        while ((status = av_read_frame(input, packet)) >= 0) {
            bytes += packet->size;
            av_packet_unref(packet);
        }
        std::cout << p.sample_rate << ' ' << p.ch_layout.nb_channels << ' '
                  << bytes / (4 * p.ch_layout.nb_channels) << ' '
                  << (p.ch_layout.order == AV_CHANNEL_ORDER_NATIVE ? p.ch_layout.u.mask : 0) << '\n';
        av_packet_free(&packet);
        avformat_close_input(&input);
        return status == AVERROR_EOF ? 0 : 1;
    }
    if (mode.starts_with("signed-")) {
        const int channels = std::stoi(std::string(mode.substr(7)));
        std::vector<std::vector<float>> samples(channels, std::vector<float>(11));
        std::vector<cli::Plane> planes;
        for (int i = 0; i < channels; ++i) {
            for (int n = 0; n < 11; ++n)
                samples[i][n] = (i % 2 ? -1 : 1) * (32 * i + n + 1);
            planes.push_back({samples[i].data(), 1});
        }
        cli::WaveFile wave(argv[2], 48000, channels,
                           channels == 2 ? AV_CH_LAYOUT_STEREO : (channels == 6 ? AV_CH_LAYOUT_5POINT1 : 0));
        wave.append(planes, 0, 11);
        wave.close();
        return 0;
    }
    std::ofstream out(argv[2], std::ios::binary);
    if (mode == "motion") {
        write_motion(out);
    } else if (mode == "marker-prefixes") {
        write_marker_prefixes(out);
    } else if (mode == "programmes") {
        write_programmes(out);
    } else if (mode == "multi-dependent") {
        write_multi_dependent(out);
    } else if (mode == "native") {
        auto paired = eac3_fixture::mono_with_joc_oamd();
        eac3_fixture::write(paired, 6013 + 12, 8, (5 << 5) | 17);
        eac3_fixture::update_crc(paired);
        out.write(reinterpret_cast<const char *>(paired.data()), paired.size());

        // In the next AU, replace the OAMD ID and signal a reserved JOC downmix.
        auto joc = paired;
        eac3_fixture::write(joc, 5813, 5, 13);
        eac3_fixture::write(joc, 6013, 3, 7);
        eac3_fixture::update_crc(joc);
        for (size_t i = 0; i < joc.size(); i += 2) std::swap(joc[i], joc[i + 1]);
        out.write(reinterpret_cast<const char *>(joc.data()), joc.size());

        // Keep the OAMD payload, signal version 2 and replace the JOC ID.
        auto oamd = paired;
        eac3_fixture::write(oamd, 5853, 2, 2);
        eac3_fixture::write(oamd, 5973, 5, 13);
        eac3_fixture::update_crc(oamd);
        out.write(reinterpret_cast<const char *>(oamd.data()), oamd.size());

        eac3_fixture::write(paired, 5813, 5, 13); // Valid standalone JOC.
        eac3_fixture::update_crc(paired);
        out.write(reinterpret_cast<const char *>(paired.data()), paired.size());
    } else if (mode == "ac3" || mode == "dependent" || mode == "donor") {
        const auto core = eac3_fixture::ac3_mono();
        auto tone = eac3_fixture::mono_frame(6, false, false, mode == "dependent");
        eac3_fixture::write(tone.bytes, tone.gaq_group_offset + 5, 9, 112);
        if (mode == "dependent") eac3_fixture::write(tone.bytes, 52, 16, 0x1000);
        eac3_fixture::update_crc(tone.bytes);
        for (int i = 0; i < 4; ++i) {
            if (mode != "donor") out.write(reinterpret_cast<const char *>(core.data()), core.size());
            if (mode != "ac3") out.write(reinterpret_cast<const char *>(tone.bytes.data()), tone.bytes.size());
        }
    } else if (mode == "short" || mode == "complete") {
        for (auto blocks : (mode == "short" ? std::vector{1, 2, 3, 1, 2, 3} : std::vector{3, 3, 3, 3})) {
            std::array<std::optional<uint8_t>, 2> extra{};
            auto frame = eac3_fixture::channel_frame(1, false, 8000, false, {}, {},
                                                     {std::span(extra).first(blocks - 1)});
            out.write(reinterpret_cast<const char *>(frame.data()), frame.size());
        }
    } else
        return 2;
    return out ? 0 : 1;
}

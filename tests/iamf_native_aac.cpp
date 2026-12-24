// SPDX-License-Identifier: Apache-2.0
// Authored IAMF v2 AAC-LC streams for the C host. Each channel has a
// distinct activation time, including the two mono streams in the 5.1 bed.
#include "fixtures/aac_lc.hpp"
#include "fixtures/iamf_mp4.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>

namespace {
using namespace iamf_fixture;
namespace mp4 = iamf_mp4_fixture;

constexpr unsigned frame = 1024, units = 8, tail = 113;

struct Bed {
    unsigned layout, coupled, rate;
    std::vector<unsigned> substreams;
};

const Bed mono{0, 0, 44100, {0}}, stereo{1, 1, 48000, {0}}, surround{2, 2, 48000, {0, 1, 2, 3}};

Bytes descriptors(const Bed& bed, unsigned samples = frame, std::int16_t roll = -1, unsigned channels = 2) {
    // IAMF 3.13.2: one DecoderConfigDescriptor. Even a single SCE uses
    // channelConfiguration 2 in the shared AudioSpecificConfig.
    Bytes config{4, 17, 0x40, 0x15, 0, 0x18, 0};
    be32(config, 192000);
    be32(config, 192000);
    append(config, {5, 2});
    const unsigned rate_index = bed.rate == 44100 ? 4 : 3;
    be16(config, (2 << 11) | (rate_index << 7) | (channels << 3));

    auto out = ia_sequence_header();
    append(out, codec_config_obu(1, "mp4a", samples, config, roll));
    append(out, channel_element(10, 1, bed.substreams, bed.layout, bed.coupled));
    append(out, mix_presentation_obu(100, bed.rate, {{10, 31, 0, {}, {}, 0, {}, 0, {}}}, 32));
    return out;
}

enum class Payload { lines, damaged, noise };

mp4::Sequence sequence(const Bed& bed, Payload payload = Payload::lines) {
    mp4::Sequence s;
    s.descriptors = descriptors(bed);
    for (unsigned u = 0; u < units; ++u) {
        auto active = [u](unsigned channel) { return u == 0 || u == channel + 1 || u == units - 1; };
        const unsigned end = u == units - 1 ? tail : 0;
        Bytes unit;
        unsigned channel = 0;
        for (auto id : bed.substreams) {
            const bool pair = id < bed.coupled;
            auto packet = pair ? aac_fixture::stereo(active(channel), active(channel + 1))
                               : aac_fixture::mono(payload == Payload::noise ? 13u : active(channel));
            // A complete OBU with a truncated AAC payload in the last mono
            // substream, after two intact units and before later intact ones.
            if (payload == Payload::damaged && u == 2 && id == bed.substreams.back()) packet.resize(1);
            append(unit, audio_frame_obu(id, packet, end, u == 0 ? frame : 0));
            channel += pair ? 2 : 1;
        }
        s.units.push_back(std::move(unit));
        s.durations.push_back(frame - end);
    }
    return s;
}

void write(const std::filesystem::path& path, const Bytes& bytes) {
    std::ofstream file(path, std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        const std::filesystem::path dir(argv[1]);
        std::filesystem::create_directories(dir);
        write(dir / "mono.iamf", sequence(mono).raw());
        auto pair = sequence(stereo);
        write(dir / "stereo.iamf", pair.raw());
        pair.descriptors = descriptors(stereo, 960);
        write(dir / "length.iamf", pair.raw());
        pair.descriptors = descriptors(stereo, frame, 0);
        write(dir / "roll.iamf", pair.raw());
        pair.descriptors = descriptors(stereo, frame, -1, 1);
        write(dir / "config.iamf", pair.raw());
        const auto bed = sequence(surround);
        write(dir / "surround.iamf", bed.raw());
        write(dir / "damaged.iamf", sequence(surround, Payload::damaged).raw());
        // Identical NOISE_HCB payloads in the centre and LFE single-channel elements.
        write(dir / "pns.iamf", sequence(surround, Payload::noise).raw());
        mp4::Options track;
        track.roll = -1;
        track.edits = {{(units - 1) * frame - tail, frame}};
        write(dir / "plain.mp4", mp4::write(bed, track));
        track.fragmented = true;
        track.fragments = 2;
        track.roll_placement = mp4::RollPlacement::fragment;
        write(dir / "fragmented.mp4", mp4::write(bed, track));
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

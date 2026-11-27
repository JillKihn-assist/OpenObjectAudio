// SPDX-License-Identifier: Apache-2.0
#include "ffmpeg_eac3_decoder.hpp"
#include "fixtures/ffmpeg/dependent_frame.hpp"
#include "ooa/renderer.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
using namespace ooa;
using Role = SpeakerRole;
using Reference = SurroundReference;
using Bytes = std::vector<std::uint8_t>;
using eac3_fixture::channel_frame;
constexpr std::uint64_t epoch = 13;
constexpr std::int64_t origin = -377;
std::size_t samples_compared{};

void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

Eac3DecodeResult decode(const Bytes& primary, const Bytes& dependent = {}) {
    Bytes au;
    for (int group = 0; group < 6; ++group) {
        au.insert(au.end(), primary.begin(), primary.end());
        au.insert(au.end(), dependent.begin(), dependent.end());
    }
    FfmpegEac3Decoder decoder({.cons_noisegen = false}, epoch, origin);
    auto result = decoder.decode(au, 19, 777);
    check(result && result.frames.size() == 6 && result.accepted_bytes == au.size(), "decoded six audio blocks");
    return result;
}

// Plane order in a separately decoded independent stream, before any dependent
// channel insertion. The expectations below explicitly assign each target role.
struct Endpoint {
    Role role;
    const Eac3DecodeResult* stream;
    std::size_t index;
};

std::shared_ptr<const SceneFrame> reordered(const SceneFrame& frame) {
    auto data = frame.data();
    auto& bed = std::get<DirectSpeakers>(data.elements.at(0).content);
    std::ranges::reverse(bed.layout);
    std::ranges::reverse(bed.signals);
    std::rotate(data.planes.begin(), data.planes.begin() + 1, data.planes.end());
    auto built = SceneFrame::create(data);
    check(bool(built), "source permutations preserve the valid scene");
    return built.frame;
}

void verify(const Eac3DecodeResult& source, Reference reference, SpeakerLayout target,
            const std::vector<Endpoint>& endpoints) {
    std::ranges::reverse(target);
    auto setup = EarRenderer::create(target, 48000, epoch);
    check(setup.error == RenderError::none, "target setup");
    for (std::size_t group = 0; group < source.frames.size(); ++group) {
        auto scene = source.frames[group].scene;
        if (group % 2) scene = reordered(*scene);
        const auto& bed = std::get<DirectSpeakers>(scene->data().elements.at(0).content);
        check(bed.surround_reference == reference, "decoded source declares the expected reference");
        auto result = setup.renderer->process(*scene);
        check(result.error == RenderError::none && result.audio.has_value(), "direct bed render");
        const auto& pcm = *result.audio;
        check(pcm.info.epoch == epoch && pcm.info.start_sample == origin + static_cast<std::int64_t>(group * 256)
              && pcm.info.sample_count == 256 && pcm.info.sample_rate == 48000, "output media interval");
        check(pcm.planes.size() == target.size() && pcm.layout.size() == target.size(), "output plane count");
        std::size_t driven{};
        for (std::size_t c = 0; c < target.size(); ++c) {
            check(pcm.layout[c].role == target[c].role && pcm.planes[c].size() == 256, "declared sink and length");
            const auto expected = std::ranges::find(endpoints, target[c].role, &Endpoint::role);
            if (expected == endpoints.end()) {
                check(std::ranges::all_of(pcm.planes[c], [](float x) { return x == 0; }), "undriven speaker");
            } else {
                const auto& block = expected->stream->frames.at(group).scene->data();
                check(pcm.planes[c] == block.planes.at(expected->index).samples, "per-sample decoded donor route");
                check(std::ranges::any_of(pcm.planes[c], [](float x) { return x != 0; }), "driven speaker");
                for (std::size_t i = 0; i < c; ++i)
                    check(pcm.planes[c] != pcm.planes[i], "each driven speaker has a distinct excitation");
                ++driven;
            }
            samples_compared += pcm.planes[c].size();
        }
        check(driven == endpoints.size(), "all required endpoints were driven");
    }
}

void missing(const Eac3DecodeResult& source, const SpeakerLayout& target) {
    auto setup = EarRenderer::create(target, 48000, epoch);
    check(setup.error == RenderError::none, "mismatched target setup");
    const auto result = setup.renderer->process(*source.frames.front().scene);
    check(result.error == RenderError::missing_speaker && !result.audio, "missing named endpoint");
}

void decode_and_render() {
    const auto stereo = decode(channel_frame(2, false, 2048));
    const auto target2 = make_layout(LayoutPreset::stereo);
    verify(stereo, Reference::as_labelled, target2, {{Role::front_left, &stereo, 0}, {Role::front_right, &stereo, 1}});

    const auto independent = channel_frame(7, true, 2048);
    const auto base = decode(independent);
    auto target6 = make_layout(LayoutPreset::surround_5_1);
    target6[4].position = PolarPosition{118, 10, 2.5};
    const std::vector<Endpoint> five{{Role::front_left, &base, 0}, {Role::front_right, &base, 1},
                                     {Role::centre, &base, 2}, {Role::lfe, &base, 3},
                                     {Role::surround_left, &base, 4}, {Role::surround_right, &base, 5}};
    verify(base, Reference::as_labelled, target6, five);
    missing(base, target2);

    const auto pair = decode(channel_frame(2, false, 8192));
    const auto front_height = decode(independent, channel_frame(2, false, 8192, true, 0x0010));
    auto elevated = five;
    elevated.insert(elevated.end(), {{Role::top_front_left, &pair, 0}, {Role::top_front_right, &pair, 1}});
    const auto itu = make_layout(LayoutPreset::itu_2_5_0);
    verify(front_height, Reference::as_labelled, itu, elevated);
    missing(front_height, make_layout(LayoutPreset::surround_5_1_2_top_side));

    const auto rear = decode(independent, channel_frame(2, false, 8192, true, 0x0200));
    auto seven = five;
    seven[4].role = Role::side_left;
    seven[5].role = Role::side_right;
    seven.insert(seven.end(), {{Role::rear_left, &pair, 0}, {Role::rear_right, &pair, 1}});
    const auto top_side = make_layout(LayoutPreset::surround_7_1_2_top_side);
    auto horizontal = top_side;
    horizontal.resize(8);
    verify(rear, Reference::side_pair, horizontal, seven);
    verify(rear, Reference::side_pair, top_side, seven);
    missing(rear, itu);
    missing(rear, target6);
    missing(base, top_side);

    // Add two independently authored U±090 signals to the decoded 7.1 bed.
    auto with_top_side = rear;
    const auto upper = decode(channel_frame(2, false, 12288));
    DirectSpeakers top_bed{{{Role::top_side_left, {}, 0}, {Role::top_side_right, {}, 0}},
                           {SignalId{201}, SignalId{202}}};
    for (std::size_t g = 0; g < with_top_side.frames.size(); ++g) {
        auto& frame = with_top_side.frames[g].scene;
        auto data = frame->data();
        data.elements.push_back({ElementId{2}, top_bed});
        for (std::size_t h = 0; h < 2; ++h)
            data.planes.push_back({top_bed.signals[h], upper.frames[g].scene->data().planes[h].samples});
        auto built = SceneFrame::create(data);
        check(bool(built), "scene with authored top-side pair");
        frame = built.frame;
    }
    auto side_endpoints = seven;
    side_endpoints.insert(side_endpoints.end(), {{Role::top_side_left, &upper, 0}, {Role::top_side_right, &upper, 1}});
    verify(with_top_side, Reference::side_pair, top_side, side_endpoints);

    const auto four = decode(channel_frame(6, false, 8192));
    const auto rear_and_height = decode(independent, channel_frame(6, false, 8192, true, 0x0210));
    seven[6].stream = seven[7].stream = &four;
    seven.insert(seven.end(), {{Role::top_front_left, &four, 2}, {Role::top_front_right, &four, 3}});
    auto ten = horizontal;
    ten.insert(ten.end(), itu.end() - 2, itu.end());
    verify(rear_and_height, Reference::side_pair, ten, seven);
    missing(rear_and_height, top_side);

    // Lsd/Rsd add horizontal identities beyond the standard seven.
    const auto extended = decode(independent, channel_frame(6, false, 8192, true, 0x0240));
    auto extended_roles = five;
    extended_roles.insert(extended_roles.end(), {{Role::rear_left, &four, 0}, {Role::rear_right, &four, 1},
                                                 {Role::surround_direct_left, &four, 2}, {Role::surround_direct_right, &four, 3}});
    auto extension_target = target6;
    extension_target.insert(extension_target.end(), horizontal.begin() + 6, horizontal.end());
    extension_target.push_back({Role::surround_direct_left, PolarPosition{90, 0, 1}, 0});
    extension_target.push_back({Role::surround_direct_right, PolarPosition{-90, 0, 1}, 0});
    verify(extended, Reference::as_labelled, extension_target, extended_roles);
}
} // namespace

int main() {
    try {
        decode_and_render();
        std::cout << samples_compared << " output sample comparisons across 2/6/8/10-channel targets\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_renderer.hpp>
#include "truehd_file.hpp"
#ifdef OOA_HAVE_SCENE_BINAURAL
#include "../src/renderers/scene_binaural.hpp"
#endif
#ifdef OOA_ISF_HEADER
#include OOA_ISF_HEADER
#endif

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <iostream>
#include <utility>

namespace {
using namespace ooa;

constexpr auto usage =
    "ooa_truehd_render --target LAYOUT [--profile NAME] [--start-sample N] [--frames N] input.thd output.f32le\n"
    "Render the fourth presentation of aligned 48 kHz FBA to interleaved float32 in OOA speaker order.\n"
    "Layouts: 2.0, 5.1, 7.1, 5.1.2, 5.1.4, 7.1.2, 7.1.4, 9.1.6.\n"
#ifdef OOA_HAVE_SCENE_BINAURAL
    "Headphones: --target binaural [--filters oar-ambient|oar-direct|oar-reverberant] via 7.1.4.\n"
#endif
    "Profiles: native-room-s420-s448-v2 (default), ooa-room-v1, ooa-isf-reference-v1, ooa-isf-916-approx-v1.\n"
    "Ranges count from frame zero. The full stream is decoded and checked. Output must be a new file.\n";

constexpr std::pair<std::string_view, OamdLayout> layouts[]{
    {"2.0", OamdLayout::stereo}, {"5.1", OamdLayout::surround_5_1}, {"7.1", OamdLayout::surround_7_1},
    {"5.1.2", OamdLayout::surround_5_1_2_top_side}, {"5.1.4", OamdLayout::surround_5_1_4},
    {"7.1.2", OamdLayout::surround_7_1_2_top_side}, {"7.1.4", OamdLayout::surround_7_1_4},
    {"9.1.6", OamdLayout::surround_9_1_6}};
constexpr std::pair<std::string_view, OamdRenderProfile> profiles[]{
    {"native-room-s420-s448-v2", OamdRenderProfile::native_room_s420_s448_v2},
    {"ooa-room-v1", OamdRenderProfile::ooa_room_v1},
    {"ooa-isf-reference-v1", OamdRenderProfile::ooa_isf_reference_v1},
    {"ooa-isf-916-approx-v1", OamdRenderProfile::ooa_isf_916_approx_v1}};

struct Options {
    std::string_view target, profile = profiles[0].first;
    std::uint64_t start{};
    std::optional<std::uint64_t> frames;
    OamdRenderConfig config;
#ifdef OOA_HAVE_SCENE_BINAURAL
    std::optional<std::string_view> filters;
#endif
};

bool parse(int argc, char** argv, Options& options) {
    if (argc < 5 || argc % 2 == 0) return false;
    for (int i = 1; i < argc - 2; i += 2) {
        const std::string_view key(argv[i]), value(argv[i + 1]);
        if (key == "--target") options.target = value;
        else if (key == "--profile") options.profile = value;
#ifdef OOA_HAVE_SCENE_BINAURAL
        else if (key == "--filters") options.filters = value;
#endif
        else {
            std::uint64_t n;
            const auto end = value.data() + value.size();
            const auto result = std::from_chars(value.data(), end, n);
            if (result.ec != std::errc{} || result.ptr != end) return false;
            if (key == "--start-sample") options.start = n;
            else if (key == "--frames" && n) options.frames = n;
            else return false;
        }
    }
    for (auto [name, id] : layouts)
        if (name == options.target) options.config.target = make_oamd_layout(id);
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (options.target == "binaural") {
        options.config.target = make_oamd_layout(OamdLayout::surround_7_1_4);
        if (!options.filters) options.filters = default_binaural_filter_set;
    } else if (options.filters) return false;
#endif
    if (options.config.target.empty()) return false;
    options.config.sample_rate = 48000;
#ifdef OOA_ISF_HEADER
    options.config.isf_matrices = etsi_ts103190::isf_matrices;
#endif
    for (auto [name, id] : profiles)
        if (name == options.profile) {
            options.config.profile = id;
            return true;
        }
    return false;
}

std::string_view diagnostic(OamdRenderError code) {
    using enum OamdRenderError;
    switch (code) {
    case none: return {};
    case missing_metadata: return "missing_metadata";
    case reserved_metadata: return "reserved_metadata";
    case unsupported_element: return "unsupported_element";
    case ambiguous_frame_controls: return "ambiguous_frame_controls";
    case missing_isf_matrix: return "missing_isf_matrix";
    case unsupported_balance: return "unsupported_balance";
    case unsupported_warp: return "unsupported_warp";
    case missing_screen: return "missing_screen";
    case undefined_position: return "undefined_position";
    case empty_zone: return "empty_zone";
    case numeric_overflow: return "numeric_overflow";
    case invalid_isf_matrix: return "invalid_isf_matrix";
    case unsupported_isf_trim: return "unsupported_isf_trim";
    default: return "invalid_render_configuration";
    }
}

bool render(std::istream& input, std::FILE* output, TruehdRenderer& renderer, const Options& options) {
    std::vector<std::uint8_t> packed;
    std::uint64_t position = 0, written = 0;
    unsigned delay_remaining = 0;
#ifdef OOA_HAVE_SCENE_BINAURAL
    std::unique_ptr<SceneBinauralRenderer> ears;
    if (options.filters) {
        SceneBinauralConfig config;
        config.rendered_bed = true;
        config.filters = *options.filters;
        auto setup = SceneBinauralRenderer::create(config);
        if (!setup.renderer) {
            std::cerr << (setup.error == RenderError::unknown_binaural_filters ?
                          "unknown_binaural_filters" : "binaural_setup_failed") << '\n';
            return false;
        }
        ears = std::move(setup.renderer);
        delay_remaining = ears->delay_samples();
    }
#endif
    const auto failed = [](const TruehdRenderResult& result) {
        std::cerr << "TrueHD AU at byte " << result.byte_offset << ": " << result.error;
        if (result.render_error != OamdRenderError::none) std::cerr << ' ' << diagnostic(result.render_error);
        std::cerr << '\n';
        return false;
    };
    // Resolve the user range on the delay-compensated output clock. Even a
    // slice starting mid-stream needs the preceding samples in the filters.
    const auto write = [&](const auto& planes, unsigned channels, unsigned frames) {
        const auto delay = std::min(frames, delay_remaining);
        delay_remaining -= delay;
        frames -= delay;
        const auto skip = std::min<std::uint64_t>(frames, std::max(options.start, position) - position);
        position += frames;
        auto count = frames - skip;
        if (options.frames) count = std::min(count, *options.frames - written);
        if (!count) return true;
        packed.resize(static_cast<std::size_t>(count) * channels * 4);
        auto out = packed.begin();
        for (auto i = delay + skip; i < delay + skip + count; ++i) {
            for (unsigned ch = 0; ch < channels; ++ch) {
                const auto bits = std::bit_cast<std::uint32_t>(planes[ch][i]);
                for (unsigned k = 0; k < 32; k += 8)
                    *out++ = static_cast<std::uint8_t>(bits >> k);
            }
        }
        if (std::fwrite(packed.data(), 1, packed.size(), output) != packed.size()) {
            std::cerr << "PCM write error\n";
            return false;
        }
        written += count;
        return true;
    };
    const auto consume = [&](const TruehdRenderResult& block) {
#ifdef OOA_HAVE_SCENE_BINAURAL
        if (ears) {
            RenderedAudio bed{{block.epoch, 48000, static_cast<std::int64_t>(block.output_sample), block.frames, {}},
                              options.config.target, {}};
            bed.planes.reserve(block.channels);
            for (unsigned i = 0; i < block.channels; ++i) {
                const auto first = block.planes[i].begin();
                bed.planes.emplace_back(first, first + block.frames);
            }
            const auto result = ears->process_bed(std::move(bed));
            if (!result.audio) {
                std::cerr << "Binaural rendering failed at byte " << block.byte_offset << '\n';
                return false;
            }
            return write(result.audio->planes, 2, block.frames);
        }
#endif
        return write(block.planes, block.channels, block.frames);
    };
    if (!truehd_blocks(input, renderer, consume, failed)) return false;
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (ears) {
        const auto tail = ears->flush();
        const auto delay = ears->delay_samples();
        if (!tail.audio || tail.audio->info.sample_count < delay) {
            std::cerr << "Binaural flush failed\n";
            return false;
        }
        if (!write(tail.audio->planes, 2, delay)) return false;
    }
#endif
    if (!written || (options.frames && *options.frames != written)) {
        std::cerr << "range_out_of_bounds\n";
        return false;
    }
    std::cout << "48000 Hz, " << options.target << ", " << written << " frames, " << options.profile;
#ifdef OOA_HAVE_SCENE_BINAURAL
    if (options.filters) std::cout << ", " << *options.filters;
#endif
    std::cout << '\n';
    return true;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    Options options;
    if (!parse(argc, argv, options)) {
        std::cerr << usage;
        return 2;
    }
    auto setup = ooa::TruehdRenderer::create(options.config);
    if (!setup.renderer) {
        std::cerr << diagnostic(setup.error) << '\n';
        return 1;
    }
    return truehd_file(argv[argc - 2], argv[argc - 1], [&](std::istream& input, std::FILE* output) {
        return render(input, output, *setup.renderer, options);
    });
}

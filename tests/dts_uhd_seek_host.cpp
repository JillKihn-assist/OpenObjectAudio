// SPDX-License-Identifier: Apache-2.0
// Standalone C++20 consumer of the installed SDK.
#include <ooa/dts_uhd_seek.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Bytes = std::span<const std::uint8_t>;
using Audio = std::span<const float>;
constexpr std::uint64_t tick = 512;

void require(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) throw std::runtime_error("DTS-UHD seek host mismatch at line " + std::to_string(where.line()));
}

// Disjoint packet extents with identical low 32 bits, as in a sparse file.
constexpr std::uint64_t offset(std::uint64_t packet) { return ((packet + 1) << 32) + 37; }

void exercise(const std::array<Bytes, 2>& pair, ooa_render_config config) {
    const bool ears = config.layout == OOA_BINAURAL;
    const unsigned channels = ears ? 2 : 6;
    const unsigned delay = ears ? config.binaural_block_samples - 1 : config.decorrelation ? 255 : 0;
    constexpr std::size_t budget = 3;
    ooa::DtsUhdSeekIndex index(config, tick, budget);
    require(index.channels() == channels && index.sample_rate() == 48000);
    require(index.speakers().size() == (ears ? 0 : channels));
    if (!ears) require(index.speakers().front().role == OOA_FRONT_LEFT);
    std::vector<float> sequential;
    std::uint64_t supplied = 0, epoch = config.epoch;
    const auto collect = [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned count) {
        require(r.epoch == config.epoch && r.delay_samples == delay);
        require(r.start_sample == static_cast<std::int64_t>(sequential.size() / channels));
        require(first == 0 && count == r.output_frames && pcm.size() == count * channels);
        require(r.filter_tail ? r.start_sample == static_cast<std::int64_t>(supplied * tick) : count == tick);
        sequential.insert(sequential.end(), pcm.begin(), pcm.end());
    };

    const auto replay = [&](std::uint64_t start, std::uint64_t count) {
        const auto point = index.checkpoint_frame(start);
        require(point <= start && point % tick == 0);
        auto packet = point / tick;
        std::uint64_t bytes = 0, cursor = start;
        const auto load = [&](std::uint64_t at, std::span<std::uint8_t> dst) {
            require(packet < supplied && at == offset(packet));
            const auto au = pair[packet++ % 2];
            require(dst.size() == au.size());
            std::copy(au.begin(), au.end(), dst.begin());
            bytes += dst.size();
        };
        ++epoch;
        const auto cost = index.read(start, count, epoch, load,
            [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned take) {
                require(r.epoch == epoch && r.delay_samples == delay);
                require(r.start_sample + first == static_cast<std::int64_t>(cursor + delay));
                require(bool(r.filter_tail) == (cursor + delay >= supplied * tick));
                require(pcm.size() == r.output_frames * channels && take && first + take <= r.output_frames);
                const auto slice = pcm.subspan(first * channels, take * channels);
                const auto base = (cursor + delay) * channels;
                require(base + slice.size() <= sequential.size());
                require(std::equal(slice.begin(), slice.end(), sequential.data() + base));
                cursor += take;
            });
        require(cursor == start + count && cost.bytes_read == bytes && cost.preroll_frames == start - point);
    };
    const auto reject_past_end = [&] {
        try {
            index.read(index.frames() - 1, 2, ++epoch, [](auto, auto) { require(false); },
                       [](auto&, auto, auto, auto) { require(false); });
            require(false);
        } catch (const std::out_of_range&) {}
    };

    // The second AU inherits the first AU's mapping and smoothing. Exercise
    // that checkpoint before the budget forces the index to thin its entries.
    while (supplied < 8) {
        const auto info = index.append(offset(supplied), pair[supplied % 2], collect);
        require(info.sample_count == tick && info.signal_count == 2 && index.delay_samples() == delay);
        ++supplied;
        require(index.decoded_frames() == supplied * tick && index.frames() == supplied * tick - delay);
        require(index.checkpoints() <= budget && sequential.size() == supplied * tick * channels);
        if (supplied != 2) continue;
        require(index.checkpoint_frame(tick) == tick);
        if (!ears) {
            // Element 7 rises from silence for 512 samples, then moves to the surround.
            const double front = (1 - std::pow(0.9999, tick)) * 0.9999 * (9000 + tick) / 32768;
            require(std::abs(sequential.at((tick + delay) * channels) - front) < 1e-6);
        }
        replay(tick, index.frames() - tick);
        reject_past_end();
        bool delivered = false;
        try {
            index.read(0, index.frames(), ++epoch, [&](std::uint64_t at, std::span<std::uint8_t> dst) {
                if (at == offset(1)) throw std::ios_base::failure("cancelled");
                require(at == offset(0) && dst.size() == pair[0].size());
                std::copy(pair[0].begin(), pair[0].end(), dst.begin());
            }, [&](auto&, auto, auto, auto) { delivered = true; });
            require(false);
        } catch (const std::ios_base::failure&) {}
        require(delivered);
        replay(tick, 1);
        replay(tick - delay - 1, 3);
    }
    const auto prefix = index.frames();
    index.finish(collect);
    require(index.frames() == supplied * tick && index.checkpoints() <= budget);
    require(std::ranges::any_of(sequential, [](float x) { return std::abs(x) > 1e-5f; }));
    if (delay) {
        require(sequential.size() > (index.frames() + delay) * channels);
        replay(prefix - 1, delay + 1);
    }
    replay(index.frames() - 1, 1);
    replay(0, index.frames());
    reject_past_end();
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 2);
    std::ifstream file(std::filesystem::path(argv[1]) / "smooth.dtsuhd", std::ios::binary);
    const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{file}, {});
    constexpr std::array<std::uint8_t, 4> predictive{0x71, 0xc4, 0x42, 0xe8};
    const auto split = std::ranges::search(data, predictive).begin();
    require(split != data.begin() && split != data.end());
    const std::array<Bytes, 2> pair{Bytes(data.begin(), split), Bytes(split, data.end())};
    ooa_render_config config{};
    config.struct_size = sizeof(config);
    config.profile = OOA_SCENE_PROFILE;
    config.layout = OOA_5_1;
    config.sample_rate = 48000;
    config.epoch = UINT64_C(0x100000013);
    exercise(pair, config);
    config.decorrelation = 1;
    exercise(pair, config);

    ooa_api_v1 api{};
    require(ooa_get_api(1, 10, sizeof(api), &api) == OOA_OK);
    ooa_capability_query query{};
    query.struct_size = sizeof(query);
    query.feature = OOA_CAP_SCENE_BINAURAL;
    query.required_flags = OOA_SCENE_CLONEABLE;
    ooa_capability_info info{};
    info.struct_size = sizeof(info);
    require(api.query_capability(&query, &info) == OOA_OK);
    if (info.supported) {
        config.layout = OOA_BINAURAL;
        config.decorrelation = 0;
        config.binaural_block_samples = 192; // A checkpoint splits a filter block.
        config.binaural_filters = "oar-direct";
        exercise(pair, config);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

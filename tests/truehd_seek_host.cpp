// SPDX-License-Identifier: Apache-2.0
// C++20 host using only the installed header and the libooa function table.
#include <ooa/truehd_seek.hpp>

#include <fstream>
#include <iostream>

namespace {
void require(bool ok) {
    if (!ok) throw std::runtime_error("TrueHD seek host mismatch");
}
} // namespace

int main() try {
    std::ifstream input("timeline.thd", std::ios::binary);
    std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{input}, {});
    require(!data.empty());
    ooa_truehd_config config{};
    config.struct_size = sizeof(config);
    config.presentation = OOA_TRUEHD_FOURTH;
    config.epoch = 10;
    ooa::TruehdSeekIndex index(config, 39, 4);
    std::size_t supplied = 0;
    auto load = [&](std::uint64_t offset, std::span<std::uint8_t> destination) {
        require(offset <= supplied && destination.size() <= supplied - offset);
        std::copy_n(data.data() + offset, destination.size(), destination.begin());
    };
    const auto verify = [](const ooa_truehd_block& b, unsigned start, unsigned first, unsigned count) {
        require(b.channels == 3 && b.slots && !b.speaker_roles);
        require(b.output_sample + first == 65520 + start);
        require((b.oamd_bytes != 0) == (start < 40 || start / 40 == 2));
        for (unsigned i = 0; i < count; ++i)
            require(b.planes[2][first + i] == (32 + (start + i) / 40) / 512.f);
    };
    const auto read = [&](unsigned start, unsigned count) {
        unsigned n = 0;
        auto cost = index.read(start, count, 77, load,
            [&](const ooa_truehd_block& b, unsigned first, unsigned take) {
                require(b.epoch == 77);
                verify(b, start + n, first, take);
                n += take;
            });
        require(n == count && cost.bytes_read <= supplied);
    };
    unsigned delivered = 0;
    for (auto byte : data) {
        ++supplied;
        index.append({&byte, 1}, [&](const ooa_truehd_block& b) {
            require(b.epoch == 10);
            verify(b, delivered, 0, b.frames);
            delivered += b.frames;
        });
        // The playback cursor is inside the next AU while a second
        // worker replays the already available prefix on its own epoch.
        if (supplied == data.size() - 1) {
            require(index.frames() == 320);
            read(79, 241);
            try {
                read(320, 1);
                return 1;
            } catch (const std::out_of_range&) {}
        }
    }
    index.finish();
    require(delivered == 353 && index.frames() == delivered && index.checkpoints() <= 4);
    try {
        index.read(40, 1, 42, [](auto, auto) { throw std::ios_base::failure("read cancelled"); },
                   [](auto&, auto, auto) {});
        return 1;
    } catch (const std::ios_base::failure&) {}
    read(352, 1);
    read(0, 353);

    ooa_api_v1 api{};
    require(ooa_get_api(1, 7, sizeof(api), &api) == OOA_OK);
    ooa_capability_query query{};
    query.struct_size = sizeof(query);
    query.feature = OOA_CAP_TRUEHD_BINAURAL;
    query.required_flags = OOA_TRUEHD_CLONEABLE;
    ooa_capability_info info{};
    info.struct_size = sizeof(info);
    require(api.query_capability(&query, &info) == OOA_OK);
    if (!info.supported) return 0;

    config.layout = OOA_BINAURAL;
    ooa::TruehdSeekIndex ears(config, 40, 12);
    std::vector<float> continuous;
    const auto collect = [&](const ooa_truehd_block& b) {
        require(b.delay_samples == 255 && b.channels == 2);
        for (unsigned i = 0; i < b.frames; ++i) continuous.push_back(b.planes[0][i]);
    };
    ears.append(data, collect);
    require(ears.decoded_frames() == 353 && ears.frames() == 98 && continuous.size() == 353);
    const auto replay = [&](unsigned first, unsigned count) {
        unsigned at = first;
        ears.read(first, count, 83, load, [&](const ooa_truehd_block& b, unsigned skip, unsigned n) {
            require(b.epoch == 83 && b.output_sample - b.delay_samples + skip == 65520 + at);
            for (unsigned i = 0; i < n; ++i, ++at)
                require(b.planes[0][skip + i] == continuous.at(255 + at));
        });
        require(at == first + count);
    };
    replay(40, 58);
    try {
        replay(98, 1);
        return 1;
    } catch (const std::out_of_range&) {}
    ears.finish(collect);
    require(ears.frames() == 353);
    replay(97, 256);
    replay(352, 1);
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

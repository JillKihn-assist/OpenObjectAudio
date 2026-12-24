// SPDX-License-Identifier: Apache-2.0
// Standalone C++20 consumer of the installed SDK.
#include <ooa/dts_uhd_seek.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using Bytes = std::span<const std::uint8_t>;
using Audio = std::span<const float>;
constexpr std::uint64_t tick = 512;

void require(bool ok, std::source_location where = std::source_location::current()) {
    if (!ok) throw std::runtime_error("DTS seek host mismatch at line " + std::to_string(where.line()));
}

// Disjoint packet extents with identical low 32 bits, as in a sparse file.
constexpr std::uint64_t offset(std::uint64_t packet) { return ((packet + 1) << 32) + 37; }

enum class Motion { smooth, surrounds, crossing };

// The two sources use different bipolar ramps. A short pair moves
// front to rear, and the long AU exchanges left/right at clock tick 512.
void check_direct_pcm(Audio pcm, Motion motion, unsigned packet) {
    const bool crossing = motion == Motion::crossing;
    const unsigned left = !crossing && packet % 2 ? 4 : 0;
    const unsigned samples = static_cast<unsigned>(pcm.size() / 6);
    for (unsigned i = 0; i < samples; ++i) {
        const unsigned t = crossing ? i : packet * samples + i;
        const unsigned swap = crossing && i >= 4 * tick;
        const double a = (9000 + t) / ((t & 2) ? -32768.0 : 32768.0);
        const double b = (3000 + t) / ((t & 1) ? -32768.0 : 32768.0) * (23170.0 / 32768);
        for (unsigned c = 0; c < 6; ++c) {
            const double expected = c == left + swap ? a : c == left + 1 - swap ? b : 0;
            require(std::abs(pcm[6 * i + c] - expected) < 1e-6);
        }
    }
}

#if OOA_ABI_MINOR >= 97
void queue_turns(auto& index, std::int64_t origin) {
    for (int i = 0; i <= 32; ++i) {
        const auto angle = std::sin(i * 0.23) * 0.7;
        index.add_head_pose({sizeof(ooa_head_pose), 0, origin + 203 * i, std::cos(angle), 0., 0., std::sin(angle)});
    }
}

void check_androidx_ranges(Bytes data, std::span<const std::size_t> lengths, std::uint32_t profile) {
    ooa_render_config config{};
    config.struct_size = sizeof(config);
    config.sample_rate = 48000;
    config.profile = OOA_SCENE_PROFILE;
    config.layout = OOA_BINAURAL;
    config.required_flags = OOA_RENDER_CLONE_HEAD_POSES;
    config.binaural_block_samples = 441;
    ooa_dts_config input{};
    input.struct_size = sizeof(input);
    input.presentation = OOA_DTS_NATIVE_ACE_V1;
    input.input_mode = OOA_ACCESS_UNIT;
    input.start_sample = -997;
    input.required_flags = profile;
    input.ace = {0, 10, {OOA_LFE, OOA_CENTRE, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT,
                         OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT,
                         OOA_FRONT_LEFT, OOA_FRONT_RIGHT}};
    for (const auto* filter : {"oar-direct", "oar-ambient", "oar-reverberant"}) {
        config.binaural_filters = filter;
        for (auto mode : {OOA_DTS_ACE_UNIFORM11, OOA_DTS_ACE_UNARY21}) {
            input.ace.prediction = mode;
            ooa::DtsUhdSeekIndex index(config, input, 2048, 17);
            // 120 Hz yaw and pitch, with an endpoint beyond the final AU.
            for (int t = 0; t <= 240000; t += 400) {
                const double z = 1.18 * std::sin(t * .00011), x = .36 * std::sin(t * .00021);
                index.add_head_pose({sizeof(ooa_head_pose), 0, t + input.start_sample,
                                     std::cos(z) * std::cos(x), std::cos(z) * std::sin(x),
                                     std::sin(z) * std::sin(x), std::sin(z) * std::cos(x)});
            }
            std::vector<float> pcm;
            const auto collect = [&](const ooa_render_result& r, Audio block, unsigned, unsigned) {
                require(r.start_sample == input.start_sample + static_cast<std::int64_t>(pcm.size() / 2));
                pcm.insert(pcm.end(), block.begin(), block.end());
            };
            std::size_t byte = 0;
            for (const auto n : lengths) {
                require(n <= data.size() - byte);
                index.append(byte, Bytes(data).subspan(byte, n), collect);
                byte += n;
            }
            index.finish(collect);
            require(byte == data.size() && index.delay_samples() == 440 && index.frames() == lengths.size() * 1024);
            require(index.checkpoints() > 1 && index.checkpoints() <= 17);
            require(std::ranges::any_of(pcm, [](float v) { return std::abs(v) > .001f; }));
            const auto load = [&](std::uint64_t at, std::span<std::uint8_t> dst) {
                require(at <= data.size() && dst.size() <= data.size() - at);
                std::copy_n(data.data() + at, dst.size(), dst.begin());
            };
            std::uint64_t epoch = 0;
            const auto compare = [&](std::uint64_t start, std::uint64_t count) {
                auto cursor = start + index.delay_samples();
                ++epoch;
                index.read(start, count, epoch, load, [&](const ooa_render_result& r, Audio block,
                                                         unsigned first, unsigned take) {
                    require(r.epoch == epoch && r.start_sample + first ==
                            input.start_sample + static_cast<std::int64_t>(cursor));
                    const auto part = block.subspan(2 * first, 2 * take);
                    require(2 * cursor + part.size() <= pcm.size());
                    require(std::memcmp(pcm.data() + 2 * cursor, part.data(), part.size_bytes()) == 0);
                    cursor += take;
                });
                require(cursor == start + index.delay_samples() + count);
            };
            compare(index.frames() - 1, 1);
            // Coprime stride visits every AU once in nonsequential order.
            for (unsigned i = 0; i < lengths.size(); ++i) compare(i * 137 % lengths.size() * 1024, 1024);
            compare(185 * 1024 - 32, 2516);
            compare(0, index.frames());
            std::cout << filter << " prediction=" << mode << " profile=" << profile
                      << " checkpoints=" << index.checkpoints()
                      << " ranges=" << epoch << " bit-exact\n";
        }
    }
}

// Optional AndroidX stream. The Python driver checks the sample digest and
// supplies the AU lengths. The surround and height pairs use a test order.
void androidx_ranges(const char* path) {
    std::ifstream file(path, std::ios::binary);
    const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{file}, {});
    std::vector<std::size_t> lengths;
    for (std::size_t n; std::cin >> n;) lengths.push_back(n);
    require(lengths.size() == 234);
    check_androidx_ranges(data, lengths, 0);
#if OOA_ABI_MINOR >= 98
    ooa_api_v1 api{};
    if (ooa_get_api(1, 98, sizeof(api), &api) == OOA_OK)
        check_androidx_ranges(data, lengths, OOA_DTS_ACE_ENVELOPE_V1);
#endif
}
#endif

std::vector<float> exercise(const std::array<Bytes, 2>& pair, ooa_render_config config, Motion motion = Motion::smooth) {
    const auto samples = motion == Motion::smooth ? tick : motion == Motion::surrounds ? 4 * tick : 32 * tick;
    const bool ears = config.layout == OOA_BINAURAL;
    const unsigned channels = ears ? 2 : 6;
    const unsigned delay = ears ? config.binaural_block_samples - 1 : config.decorrelation ? 255 : 0;
    constexpr std::size_t budget = 3;
    ooa::DtsUhdSeekIndex index(config, samples, budget);
#if OOA_ABI_MINOR >= 97
    const bool tracking = (config.required_flags & OOA_RENDER_CLONE_HEAD_POSES) != 0;
    if (tracking) queue_turns(index, 0);
    else if (ears) {
        try {
            queue_turns(index, 0);
            require(false);
        } catch (const std::logic_error&) {}
    }
#endif
    require(index.channels() == channels && index.sample_rate() == config.sample_rate);
    require(index.speakers().size() == (ears ? 0 : channels));
    if (!ears) require(index.speakers().front().role == OOA_FRONT_LEFT);
    std::vector<float> sequential;
    std::uint64_t supplied = 0, epoch = config.epoch;
    const auto collect = [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned count) {
        require(r.epoch == config.epoch && r.delay_samples == delay);
        require(r.start_sample == static_cast<std::int64_t>(sequential.size() / channels));
        require(first == 0 && count == r.output_frames && pcm.size() == count * channels);
        require(r.filter_tail ? r.start_sample == static_cast<std::int64_t>(supplied * samples) : count == samples);
        if (motion != Motion::smooth) check_direct_pcm(pcm, motion, supplied % 2);
        sequential.insert(sequential.end(), pcm.begin(), pcm.end());
    };

    const auto replay = [&](std::uint64_t start, std::uint64_t count) {
        const auto point = index.checkpoint_frame(start);
        require(point <= start && point % samples == 0);
        auto packet = point / samples;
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
                require(bool(r.filter_tail) == (cursor + delay >= supplied * samples));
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

    // Exercise the first AU boundary before the budget forces the index to thin its entries.
    while (supplied < 8) {
        const auto info = index.append(offset(supplied), pair[supplied % 2], collect);
        require(info.sample_count == samples && info.signal_count == 2 && index.delay_samples() == delay);
        ++supplied;
        require(index.decoded_frames() == supplied * samples && index.frames() == supplied * samples - delay);
        require(index.checkpoints() <= budget && sequential.size() == supplied * samples * channels);
        if (supplied != 2) continue;
        require(index.checkpoint_frame(samples) == samples);
#if OOA_ABI_MINOR >= 97
        if (tracking) {
            // Late edits would invalidate snapshots taken before this AU.
            try {
                queue_turns(index, 10000);
                require(false);
            } catch (const std::logic_error&) {}
        }
#endif
        if (motion == Motion::crossing) {
            replay(4 * tick - 1, 3); // Motion update inside the long AU.
            replay(samples / 2 - 1, 3); // Cross the 8,192-sample midpoint.
        } else if (!ears && motion == Motion::smooth) {
            // Element 7 rises from silence for 512 samples, then moves to the surround.
            const double front = (1 - std::pow(0.9999, tick)) * 0.9999 * (9000 + tick) / 32768;
            require(std::abs(sequential.at((tick + delay) * channels) - front) < 1e-6);
        }
        replay(samples, index.frames() - samples);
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
        replay(samples, 1);
        replay(samples - delay - 1, 3);
    }
    const auto before_finish = index.frames();
    index.finish(collect);
    require(index.frames() == supplied * samples && index.checkpoints() <= budget);
    require(std::ranges::any_of(sequential, [](float x) { return std::abs(x) > 1e-5f; }));
    if (delay) {
        require(sequential.size() > (index.frames() + delay) * channels);
        replay(before_finish - 1, delay + 1);
    }
    replay(index.frames() - 1, 1);
    replay(0, index.frames());
    reject_past_end();
#if OOA_ABI_MINOR >= 36
    const auto& last = index.last_uhd_info();
    if (last.written_size >= offsetof(ooa_dts_info, uhd_objects) + sizeof(last.uhd_objects)) {
        const auto& rows = last.uhd_objects;
        require(rows.count == 2 && rows.stride == sizeof(ooa_dts_uhd_object));
        const auto* objects = static_cast<const ooa_dts_uhd_object*>(rows.data);
        const bool reversed = motion != Motion::crossing;
        require(objects[0].object_id == (reversed ? 11u : 7u) && objects[1].object_id == (reversed ? 7u : 11u));
    }
#endif
    return sequential;
}

void quad_rates(const std::filesystem::path& dir, ooa_render_config config) {
    constexpr std::array<std::uint8_t, 4> predictive{0x71, 0xc4, 0x42, 0xe8};
    for (auto rate : {128000u, 176400u, 192000u}) {
        config.sample_rate = rate;
        std::ifstream file(dir / ("objects-" + std::to_string(rate) + ".dtsuhd"), std::ios::binary);
        const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{file}, {});
        const auto split = std::ranges::search(data, predictive).begin();
        require(split != data.begin() && split != data.end());
        exercise({Bytes(data.begin(), split), Bytes(split, data.end())}, config, Motion::surrounds);
    }
    std::ifstream file(dir / "objects-192000-long.dtsuhd", std::ios::binary);
    const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{file}, {});
    config.sample_rate = 192000;
    // Repeat the complete sync packet so a read spans two maximum-length AUs.
    exercise({data, data}, config, Motion::crossing);
}

#if OOA_ABI_MINOR >= 36
void check_metadata_lifetime(const std::array<Bytes, 2>& pair, ooa_render_config config) {
    ooa::DtsUhdSeekIndex index(config);
    index.append(0, pair[0]);
    const auto& rows = index.last_uhd_info().uhd_objects;
    require(rows.count == 2);
    const auto* objects = static_cast<const ooa_dts_uhd_object*>(rows.data);
    require(objects[0].object_id == 7 && objects[1].object_id == 11);
    bool rejected = false;
    try {
        index.append(pair[0].size(), pair[1], [](const auto&...) {},
            [](const ooa_frame_info&, const ooa_dts_info&) { throw std::invalid_argument("container mismatch"); });
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    require(rejected && index.decoded_frames() == tick);
    require(rows.data == objects && objects[0].object_id == 7 && objects[1].object_id == 11);
}
#endif

#if OOA_ABI_MINOR >= 37
// These fixtures have FTOC markers only at the physical AU boundaries.
Bytes take_packet(Bytes& remaining) {
    constexpr std::array<std::uint8_t, 4> sync{0x40, 0x41, 0x1b, 0xf2}, predictive{0x71, 0xc4, 0x42, 0xe8};
    require(remaining.size() >= 4);
    const auto tail = remaining.subspan(4);
    const auto end = std::min(std::ranges::search(tail, sync).begin(),
                              std::ranges::search(tail, predictive).begin());
    const Bytes packet(remaining.begin(), end);
    remaining = remaining.subspan(packet.size());
    return packet;
}

void check_static_rows(const std::filesystem::path& dir, ooa_render_config config) {
    std::ifstream file(dir / "static.dtsuhd", std::ios::binary);
    const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{file}, {});
    ooa::DtsUhdSeekIndex index(config, 1024);
    Bytes remaining(data);
    const auto last = [&]() -> const ooa_dts_uhd_static_metadata& {
        const auto& rows = index.last_uhd_info().uhd_static_metadata;
        require(rows.count == 1 && rows.stride == sizeof(ooa_dts_uhd_static_metadata));
        return *static_cast<const ooa_dts_uhd_static_metadata*>(rows.data);
    };
    for (unsigned au = 0; au < 7; ++au) {
        const auto at = data.size() - remaining.size();
        index.append(at, take_packet(remaining));
        const auto& row = last();
        require(row.complete == (au != 0 && au != 4));
        require(row.reused == (au == 2 || au == 3));
        require(row.available_measurements == (row.complete ? (au < 4 ? 3u : 2u) : 1u));
        require(row.measurements[0].integrated_loudness == (au < 4 ? -24.0 : -23.0));
    }
    require(remaining.empty());
    index.finish();
    const auto& before = last();
    std::uint64_t frames = 0;
    index.read(1300, 2600, config.epoch + 1, [&](std::uint64_t at, std::span<std::uint8_t> dst) {
        const auto packet = Bytes(data).subspan(at, dst.size());
        std::copy(packet.begin(), packet.end(), dst.begin());
    }, [&](const auto&, Audio, unsigned, unsigned n) { frames += n; });
    require(frames == 2600 && &before == &last() && last().profiles[0].curve_code == 11482);
}
#endif

#if OOA_ABI_MINOR >= 39
void check_pbr_seek(const std::filesystem::path& dir, ooa_render_config config, unsigned rate, unsigned origin) {
    std::ifstream file(dir / (rate == 48000 ? "objects-pbr.dtsuhd" : "objects-192000-pbr.dtsuhd"), std::ios::binary);
    const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{file}, {});
    Bytes remaining(data);
    std::array<Bytes, 8> packets;
    const unsigned samples = rate == 48000 ? 512 : 2048;
    config.sample_rate = rate;
    config.decorrelation = 0;
    ooa::DtsUhdSeekIndex index(config, samples, packets.size());
    const auto check_audio = [&](unsigned au, Audio pcm) {
        require(pcm.size() == 6 * samples);
        if (au < 3) require(std::ranges::all_of(pcm, [](float sample) { return sample == 0; }));
        else check_direct_pcm(pcm, Motion::surrounds, au);
    };
    for (unsigned au = 0; au < packets.size(); ++au) {
        packets[au] = take_packet(remaining);
        if (au < origin) {
            index.preroll(offset(au), packets[au]);
            require(index.frames() == 0);
            continue;
        }
        const auto decoded = index.append(offset(au), packets[au],
            [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned count) {
                require(r.start_sample == (au - origin) * samples && !first && count == samples);
                check_audio(au, pcm);
            });
        require(decoded.sample_count == samples && decoded.signal_count == (au < 3 ? 0u : 2u));
        const auto& d = index.last_uhd_info();
        require(d.access_unit_bytes == packets[au].size() && d.uhd_pbr.enabled && d.uhd_pbr.muted == (au < 3));
        require(index.frames() == (au + 1 - origin) * samples);
        if (au == origin) {
            try {
                index.preroll(offset(0), packets[0]);
                require(false);
            } catch (const std::logic_error&) {}
        }
    }
    index.finish();
    require(remaining.empty() && index.frames() == (packets.size() - origin) * samples);

    auto epoch = config.epoch;
    const auto replay = [&](unsigned start, unsigned length) {
        unsigned packet = origin + start / samples, cursor = start;
        require(index.checkpoint_frame(start) == (packet - origin) * samples);
        std::uint64_t bytes = 0;
        ++epoch;
        const auto cost = index.read(start, length, epoch, [&](std::uint64_t at, std::span<std::uint8_t> dst) {
            require(at == offset(packet));
            const auto src = packets.at(packet++);
            require(dst.size() == src.size());
            std::ranges::copy(src, dst.begin());
            bytes += src.size();
        }, [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned take) {
            require(r.epoch == epoch && r.start_sample + first == cursor && take && first + take <= samples);
            check_audio(origin + cursor / samples, pcm);
            cursor += take;
        });
        require(cursor == start + length && cost.bytes_read == bytes && cost.preroll_frames == start % samples);
    };
    // AU 7 transmits only the last four audio bytes. Its snapshot must
    // already own the rest. Earlier reads also resume inside acquisition.
    replay((7 - origin) * samples + 1, samples - 1);
    replay(0, (8 - origin) * samples);
    if (origin) return;
    replay(2 * samples + 1, 3 * samples);
    replay(5 * samples - 1, samples + 2);
    replay(7 * samples, 1);
}
#endif

#if OOA_ABI_MINOR >= 80
void check_ace_seek(ooa_render_config config, unsigned origin) {
    // Stereo pulses from dts_ace.static_frames(gains=(0,54)). Two sync
    // headers carry different loudness, gain and size, with the same audio.
    static constexpr std::uint8_t muted[]{
        0x40, 0x41, 0x1b, 0xf2, 0x2a, 0x18, 0x06, 0x20, 0x68, 0x19, 0x96, 0x01,
        0x5c, 0xca, 0x80, 0x38, 0x00, 0xd8, 0x84, 0x30, 0x8a, 0xb5, 0xff, 0xff,
        0xff, 0xfc, 0x78, 0x2b, 0x0a, 0xa5};
    static constexpr std::uint8_t prediction[]{
        0x71, 0xc4, 0x42, 0xe8, 0x14, 0x0b, 0x04, 0x28, 0x89, 0x3f, 0xff, 0xff,
        0xff, 0xe3, 0xa8, 0x00, 0x79};
    static constexpr std::uint8_t audible[]{
        0x40, 0x41, 0x1b, 0xf2, 0x2a, 0x18, 0x0d, 0x20, 0x68, 0xe9, 0x67, 0x01,
        0x69, 0x7e, 0xb3, 0x6a, 0x2d, 0x8a, 0x7f, 0x0e, 0xb0, 0x00, 0x7d, 0x80,
        0xd8, 0x84, 0x30, 0x8a, 0xb5, 0xff, 0xff, 0xff, 0xfc, 0x78, 0x2b, 0x0a, 0xa5};
    const std::array<Bytes, 6> packets{muted, prediction, audible, prediction, muted, audible};
    constexpr std::array loudness{-24., -24., -20.5, -20.5, -24., -20.5};
    constexpr unsigned samples = 1024;
    if (config.layout != OOA_BINAURAL) config.layout = OOA_STEREO;
    config.decorrelation = 0;
    const unsigned delay = config.layout == OOA_BINAURAL ? config.binaural_block_samples - 1 : 0;
    ooa_dts_config input{};
    input.struct_size = sizeof(input);
    input.presentation = OOA_DTS_NATIVE_ACE_V1;
    input.input_mode = OOA_ACCESS_UNIT;
    input.start_sample = -31;
    input.source_byte_offset = UINT64_C(0x300000033);
    ooa::DtsUhdSeekIndex index(config, input, samples, 3);
#if OOA_ABI_MINOR >= 97
    if (config.required_flags & OOA_RENDER_CLONE_HEAD_POSES) queue_turns(index, input.start_sample);
#endif

    std::vector<float> sequential;
    auto byte = input.source_byte_offset;
    unsigned next = origin;
    const auto verify = [&](const ooa_frame_info& frame, const ooa_dts_info& info) {
        require(frame.epoch == config.epoch && frame.scene_bound && frame.access_unit == next - origin);
        require(frame.source_byte_offset == byte && frame.start_sample == input.start_sample + (next - origin) * samples);
        require(info.profile == OOA_DTS_UHD_ACE && info.access_unit_bytes == packets.at(next).size());
        byte += info.access_unit_bytes;
        ++next;
    };
    const auto collect = [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned count) {
        require(r.epoch == config.epoch && first == 0 && count == r.output_frames && pcm.size() == 2 * count);
        require(r.delay_samples == delay);
        require(r.start_sample == input.start_sample + static_cast<std::int64_t>(sequential.size() / 2));
        if (!r.filter_tail) {
            const auto& rows = index.last_uhd_info().uhd_static_metadata;
            require(rows.count == 1 && rows.stride == sizeof(ooa_dts_uhd_static_metadata));
            const auto& row = *static_cast<const ooa_dts_uhd_static_metadata*>(rows.data);
            require(row.measurements[0].integrated_loudness == loudness.at(next - 1));
            if (config.layout == OOA_STEREO)
                require(std::ranges::any_of(pcm, [](float v) { return v != 0; }) == (loudness[next - 1] > -24));
        }
        sequential.insert(sequential.end(), pcm.begin(), pcm.end());
    };
    auto epoch = config.epoch;
    const auto replay = [&](unsigned start, unsigned count) {
        const auto point = index.checkpoint_frame(start);
        // Non-origin checkpoints own the unfinished AU. Resume at its successor.
        auto packet = origin + point / samples + (point != 0);
        auto cursor = start + index.delay_samples();
        const auto* before = index.last_uhd_info().uhd_static_metadata.data;
        std::uint64_t bytes = 0;
        ++epoch;
        const auto cost = index.read(start, count, epoch, [&](std::uint64_t at, std::span<std::uint8_t> dst) {
            require(at == offset(packet) && dst.size() == packets.at(packet).size());
            std::ranges::copy(packets.at(packet++), dst.begin());
            bytes += dst.size();
        }, [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned take) {
            require(r.epoch == epoch && r.start_sample + first == input.start_sample + cursor);
            require(r.delay_samples == delay && bool(r.filter_tail) == (cursor >= index.decoded_frames()));
            const auto slice = pcm.subspan(2 * first, 2 * take);
            require(std::ranges::equal(slice, Audio(sequential).subspan(2 * cursor, 2 * take)));
            cursor += take;
        });
        require(cursor == start + count + index.delay_samples());
        require(cost.bytes_read == bytes && cost.preroll_frames == start - point);
        require(before == index.last_uhd_info().uhd_static_metadata.data);
    };

    for (unsigned i = 0; i < origin; ++i) index.preroll(offset(i), packets[i]);
    for (unsigned i = origin; i < packets.size(); ++i) {
        const auto out = index.append(offset(i), packets[i], collect, verify);
        require(next == i && index.decoded_frames() == (i - origin) * samples && index.checkpoints() <= 3);
        require(index.frames() == index.decoded_frames() - std::min<std::uint64_t>(delay, index.decoded_frames()));
        if (i == origin) {
            require(!out.sample_count && !out.signal_count && !index.last_uhd_info().access_unit_bytes);
        } else {
            require(out.sample_count == samples && out.signal_count == 2);
        }
        if (i == origin + 3) {
            require(index.checkpoint_frame(samples) == samples);
            replay(2 * samples - 3, 9); // Cross a sync boundary while indexing.
        }
    }
    const auto before_finish = index.frames();
    index.finish(collect, verify);
    require(next == packets.size() && index.frames() == (packets.size() - origin) * samples);
    require(index.last_uhd_info().access_unit_bytes == sizeof(audible));
    require(index.delay_samples() == delay);
    if (delay) {
        require(sequential.size() >= (index.frames() + delay) * 2);
        const auto audible_pcm = Audio(sequential).subspan(2 * delay, 2 * index.frames());
        require(std::ranges::any_of(audible_pcm, [](float v) { return v != 0; }));
        if (before_finish) replay(static_cast<unsigned>(before_finish) - 1, 2);
        if (index.frames() > delay) replay(static_cast<unsigned>(index.frames()) - delay - 1, 2);
    }
    replay(static_cast<unsigned>(index.frames()) - 1, 1);
    replay(0, static_cast<unsigned>(index.frames()));

    if (origin || config.layout != OOA_STEREO) return;
    ooa::DtsUhdSeekIndex single(config, input);
    single.append(offset(0), audible);
    single.finish(); // No visitor or container validation.
    const auto& tail = single.last_uhd_info();
    require(single.frames() == samples && tail.access_unit_bytes == sizeof(audible));
    const auto* row = static_cast<const ooa_dts_uhd_static_metadata*>(tail.uhd_static_metadata.data);
    require(tail.uhd_static_metadata.count == 1 && row && row->measurements[0].integrated_loudness == -20.5);

    // Rejecting a container mismatch on the final AU preserves the committed prefix.
    ooa::DtsUhdSeekIndex prefix(config, input);
    prefix.append(offset(0), audible);
    prefix.append(offset(1), muted);
    const auto* before = prefix.last_uhd_info().uhd_static_metadata.data;
    try {
        prefix.finish([](const auto&...) {}, [](const auto&, const auto&) { throw std::invalid_argument("rejected"); });
        require(false);
    } catch (const std::invalid_argument&) {}
    require(prefix.frames() == samples && prefix.last_uhd_info().uhd_static_metadata.data == before);
    const std::array<Bytes, 2> pair{audible, muted};
    unsigned delivered = 0;
    prefix.read(0, samples, ++epoch, [&](std::uint64_t at, std::span<std::uint8_t> dst) {
        const auto src = pair[at == offset(0) ? 0 : 1];
        require(dst.size() == src.size());
        std::ranges::copy(src, dst.begin());
    }, [&](const auto&, Audio pcm, unsigned, unsigned take) {
        require(std::ranges::any_of(pcm, [](float v) { return v != 0; }));
        delivered += take;
    });
    require(delivered == samples);
}
#endif

// A D4 fixture with inherited ExSS fields in AU 1 and a Core residual in AU 2.
// Physical offsets are sparse, the reader clock and elementary byte origin are not.
void exercise_hd(const std::filesystem::path& dir, ooa_render_config config, bool cloneable) {
    std::ifstream file(dir / "d4-history.dts", std::ios::binary);
    const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>{file}, {});
    constexpr std::array<std::uint8_t, 4> core{0x7f, 0xfe, 0x80, 0x01};
    std::vector<Bytes> units;
    for (Bytes rest(data); !rest.empty();) {
        require(rest.size() >= core.size() && std::ranges::equal(rest.first(core.size()), core));
        const auto end = std::ranges::search(rest.subspan(core.size()), core).begin();
        units.emplace_back(rest.begin(), end);
        rest = rest.subspan(units.back().size());
    }
    require(units.size() == 8);
    ooa_dts_config input{};
    input.struct_size = sizeof(input);
    input.presentation = OOA_DTS_HD_OBJECTS_V1;
    input.required_flags = OOA_DTS_HD_EXPANDED_SOURCES;
    input.start_sample = -731;
    input.source_byte_offset = UINT64_C(0x200000055);
    ooa::DtsHdSeekIndex index(config, input, tick, units.size());
#if OOA_ABI_MINOR >= 97
    if (config.required_flags & OOA_RENDER_CLONE_HEAD_POSES) queue_turns(index, input.start_sample);
#endif
    const auto channels = index.channels();
    std::vector<float> reference;
    const auto collect = [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned count) {
        require(r.epoch == config.epoch && first == 0 && count == r.output_frames);
        require(r.start_sample == input.start_sample + static_cast<std::int64_t>(reference.size() / channels));
        reference.insert(reference.end(), pcm.begin(), pcm.end());
    };
    for (std::size_t i = 0; i < units.size(); ++i) index.append(offset(i), units[i], collect);
    index.finish(collect);
    require(index.frames() == tick * units.size() && index.checkpoints() == units.size());

    auto epoch = config.epoch;
    const auto compare = [&](unsigned packet, unsigned replay, unsigned n) {
        const auto history = cloneable ? 0u : replay;
        const auto start = tick * packet + 37;
        auto cursor = start + index.delay_samples();
        std::uint64_t bytes = 0, expected = packet - history;
        ++epoch;
        const auto cost = index.read(start, n, epoch,
            [&](std::uint64_t at, std::span<std::uint8_t> dst) {
                require(at == offset(expected));
                const auto src = units.at(expected++);
                require(dst.size() == src.size());
                std::copy(src.begin(), src.end(), dst.begin());
                bytes += src.size();
            },
            [&](const ooa_render_result& r, Audio pcm, unsigned first, unsigned take) {
                require(r.epoch == epoch && r.start_sample + first == input.start_sample + static_cast<std::int64_t>(cursor));
                const auto part = pcm.subspan(first * channels, take * channels);
                require(cursor * channels + part.size() <= reference.size());
                require(std::equal(part.begin(), part.end(), reference.data() + cursor * channels));
                cursor += take;
            });
        require(cursor == start + n + index.delay_samples() && cost.bytes_read == bytes);
        require(cost.preroll_frames == 37 && cost.decoder_preroll_frames == history * tick);
    };
    compare(7, 1, 475); // includes the last sample and, for ears, the delayed tail
    compare(1, 1, 1);
    compare(3, 3, 630); // the previous positional update itself needs residual recovery
    compare(4, 1, 516);
    compare(2, 2, 12);
}
} // namespace

int main(int argc, char** argv) try {
#if OOA_ABI_MINOR >= 97
    if (argc == 3 && std::string_view(argv[1]) == "--androidx") {
        androidx_ranges(argv[2]);
        return 0;
    }
#endif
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
    quad_rates(argv[1], config);
    config.decorrelation = 1;
    exercise(pair, config);

    ooa_api_v1 api{};
    require(ooa_get_api(1, 10, sizeof(api), &api) == OOA_OK);
#if OOA_ABI_MINOR >= 36
    if (api.abi_minor >= 36) check_metadata_lifetime(pair, config);
#endif
#if OOA_ABI_MINOR >= 37
    if (api.abi_minor >= 37) check_static_rows(argv[1], config);
#endif
#if OOA_ABI_MINOR >= 39
    if (api.abi_minor >= 39) {
        for (unsigned origin : {0u, 3u, 7u}) {
            check_pbr_seek(argv[1], config, 48000, origin);
            check_pbr_seek(argv[1], config, 192000, origin);
        }
    }
#endif
    ooa_capability_query query{};
    query.struct_size = sizeof(query);
    const auto supports = [&](unsigned feature, unsigned flags = 0) {
        query.feature = feature;
        query.required_flags = flags;
        ooa_capability_info info{};
        info.struct_size = sizeof(info);
        require(api.query_capability(&query, &info) == OOA_OK);
        return info.supported;
    };
#if OOA_ABI_MINOR >= 80
    const bool ace = api.abi_minor >= 66 && supports(OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE | OOA_SCENE_CLONEABLE);
    if (ace) {
        for (unsigned origin : {0u, 1u, 5u}) check_ace_seek(config, origin);
    }
#endif
    const bool hd = supports(OOA_CAP_DTS_DECODE, OOA_DTS_HD_EXPANDED_SOURCES);
    // Older libraries reject the snapshot flag on compatibility readers.
    query.feature = OOA_CAP_DTS_DECODE;
    query.required_flags = OOA_SCENE_CLONEABLE;
    ooa_capability_info info{};
    info.struct_size = sizeof(info);
    const auto status = api.query_capability(&query, &info);
    require(status == OOA_OK || status == OOA_UNSUPPORTED);
    const bool hd_clone = status == OOA_OK && info.supported;
    if (hd && (supports(OOA_CAP_TRUEHD_RENDER) || supports(OOA_CAP_OAMD_RENDER))) {
        config.layout = OOA_7_1_4;
        config.decorrelation = 0;
        exercise_hd(argv[1], config, hd_clone);
    }
    if (supports(OOA_CAP_SCENE_BINAURAL, OOA_SCENE_CLONEABLE)) {
        config.layout = OOA_BINAURAL;
        config.decorrelation = 0;
        config.binaural_block_samples = 192; // A checkpoint splits a filter block.
        config.binaural_filters = "oar-direct";
        [[maybe_unused]] const auto fixed = exercise(pair, config);
#if OOA_ABI_MINOR >= 97
        if (api.abi_minor >= 97 && supports(OOA_CAP_SCENE_BINAURAL, OOA_RENDER_CLONE_HEAD_POSES)) {
            auto tracked = config;
            tracked.required_flags = OOA_RENDER_CLONE_HEAD_POSES;
            const auto moving = exercise(pair, tracked);
            require(moving.size() == fixed.size() && moving != fixed);
            if (ace) check_ace_seek(tracked, 1);
            if (hd) exercise_hd(argv[1], tracked, hd_clone);
        }
#endif
#if OOA_ABI_MINOR >= 80
        if (ace) {
            for (unsigned origin : {0u, 1u, 5u}) check_ace_seek(config, origin);
            // A single regular AU, shorter than the renderer delay, is
            // delivered by decoder finish and heard only during filter drain.
            auto long_block = config;
            long_block.binaural_block_samples = 2048;
            check_ace_seek(long_block, 5);
        }
#endif
        if (hd) exercise_hd(argv[1], config, hd_clone);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

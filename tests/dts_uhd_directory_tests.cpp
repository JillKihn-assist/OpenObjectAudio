// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_directory.hpp>

#include "dts_uhd_directory_fixture.hpp"

#include <iostream>
#include <string>

namespace {

using ooa::DtsUhdDirectoryProbe;
using Status = ooa::DtsProbeStatus;
using uhd_fixture::Audio;
using uhd_fixture::Bytes;
using uhd_fixture::Presentation;
using uhd_fixture::frame;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check((expression), #expression, __LINE__)

// Independently packed fields, check words from binascii.crc_hqx(data, 0xffff).
// Long revision 2.63, two differently protected metadata chunks, audio indices
// 17 (type 0x41) and 0 (NULL). The predictive frame reverses their wire order.
const Bytes timed{
    0x40, 0x41, 0x1b, 0xf2, 0x54, 0x03, 0xf5, 0x3f, 0x13, 0x57, 0x9b,
    0xdf, 0x95, 0x04, 0x82, 0x2b, 0x75, 0xa0, 0x18, 0x00, 0xda, 0x9c,
    0x01, 0xe3, 0xe3, 0x73, 0x02, 0xac, 0x01, 0x02, 0x03};
const Bytes predictive{
    0x71, 0xc4, 0x42, 0xe8, 0x28, 0x20, 0xb4, 0x01, 0x00, 0x4b, 0x1a, 0x55, 0x33};

void incremental() {
    DtsUhdDirectoryProbe probe;
    CHECK(probe.probe_frame(predictive).status == Status::error);
    for (const auto* input : {&timed, &predictive}) {
        const bool sync = input == &timed;
        const unsigned ftoc = sync ? 22 : 11;
        for (std::size_t cut = 0; cut < input->size(); ++cut) {
            const auto prefix = std::span(*input).first(cut);
            const auto result = probe.probe_frame(prefix);
            CHECK(result.status == Status::need_more && result.consumed_bytes == 0);
            CHECK(result.required_bytes > cut && result.required_bytes <= input->size());
            if (cut >= ftoc) CHECK(result.required_bytes == input->size());
            if (cut) {
                auto ending = probe;
                CHECK(ending.probe_frame(prefix, true).status == Status::error);
                CHECK(ending.probe_frame(predictive).status == Status::error);
            }
        }
        Bytes joined = *input;
        joined.insert(joined.end(), predictive.begin(), predictive.end());
        const auto result = probe.probe_frame(joined, true);
        CHECK(result.status == Status::frame_ready && result.consumed_bytes == input->size());
        const auto& f = result.frame;
        CHECK(f.frame_bytes == input->size() && f.ftoc_bytes == ftoc && f.sync_frame == sync);
        CHECK(f.presentations.size() == 1 && f.presentations[0].selectable);
        CHECK(f.interactive_limits && f.clock_rate == 44100 && f.frame_duration == 1440);
        CHECK(f.sample_rate == 176400 && f.samples == 5760);
        CHECK(f.audio.size() == 2);
        const auto& signal = f.audio[sync ? 0 : 1];
        const auto& empty = f.audio[sync ? 1 : 0];
        CHECK(signal.index == 17 && signal.id == 0x41 && signal.bytes.size() == (sync ? 3 : 2));
        CHECK(signal.bytes.data() == joined.data() + (sync ? 28 : 11));
        CHECK(empty.index == 0 && empty.id == 0 && empty.bytes.empty());
        if (sync) {
            CHECK(f.time_code == 0xf13579bdfULL && f.metadata.size() == 2);
            CHECK(f.metadata[0].crc_present && f.metadata[0].bytes.size() == 2);
            CHECK(f.metadata[0].bytes.data() == joined.data() + 22);
            CHECK(!f.metadata[1].crc_present && f.metadata[1].bytes.size() == 2);
            CHECK(f.metadata[1].bytes.data() == joined.data() + 26);
        } else {
            CHECK(!f.time_code && f.metadata.empty());
        }
    }
    CHECK(probe.probe_frame({}, true).status == Status::end);
    CHECK(probe.probe_frame(predictive).status == Status::error);
    const Bytes low_clock{0x40, 0x41, 0x1b, 0xf2, 0x2c, 0x03, 0xfb, 0x8c, 0x40, 0x00, 0x91, 0x25};
    const auto low = probe.probe_frame(low_clock);
    CHECK(low.status == Status::frame_ready && low.frame.frame_duration == 3072);
    CHECK(low.frame.clock_rate == 32000 && low.frame.sample_rate == 256000);
    CHECK(low.frame.samples == 24576 && low.frame.audio.empty() && low.frame.metadata.empty());
}

void presentation_lists() {
    // Independently packed Tables 6-15 to 6-17. Four presentations, each
    // explicit list uses a different tier. The last mask is UINT32_MAX.
    const Bytes sync{0x40, 0x41, 0x1b, 0xf2, 0x55, 0x00, 0x10, 0x29, 0xc3, 0xd8, 0x07,
                     0xee, 0x00, 0x00, 0xff, 0xff, 0xdf, 0xdd, 0xe0, 0x00, 0xdb, 0xc7};
    const Bytes update{0x71, 0xc4, 0x42, 0xe8, 0x26, 0x04, 0xe0, 0x00, 0x75, 0xe6};
    const Bytes hold{0x71, 0xc4, 0x42, 0xe8, 0x1c, 0x00, 0x78, 0xe8};
    const auto verify = [](const ooa::DtsUhdDirectoryResult& result, bool updated) {
        CHECK(result.status == Status::frame_ready);
        const auto& p = result.frame.presentations;
        CHECK(p.size() == 4 && !p[0].selectable && p[1].selectable && p[2].selectable && p[3].selectable);
        CHECK(p[1].dependencies == 1 && p[1].explicit_lists == 1 && p[1].object_masks[0] == (updated ? 0u : 1u));
        CHECK(p[2].dependencies == 3 && p[2].explicit_lists == 2 && p[2].object_masks[1] == 17);
        CHECK(p[3].dependencies == 7 && p[3].explicit_lists == 5);
        CHECK(p[3].object_masks[0] == (updated ? 7u : 272u) && p[3].object_masks[2] == UINT32_MAX);
    };
    DtsUhdDirectoryProbe probe;
    const auto original = probe.probe_frame(sync);
    verify(original, false);
    auto copy = probe;
    verify(probe.probe_frame(update), true);
    verify(probe.probe_frame(hold), true);
    verify(copy.probe_frame(hold), false);
    verify(original, false);
    verify(probe.probe_frame(sync), false);
    // The 32-bit payload plus the capacity of the earlier tiers is 2^32.
    const Bytes overflow{0x71, 0xc4, 0x42, 0xe8, 0x30, 0x7f, 0xff, 0xf7, 0xf7, 0x80, 0x00, 0x4b, 0x15};
    CHECK(probe.probe_frame(overflow).status == Status::error);
    CHECK(probe.probe_frame(hold).status == Status::error);
    CHECK(copy.probe_frame(Bytes{0x71, 0xc4, 0x42, 0xe8, 0x1c, 0x7d, 0xd7, 0xd2}).status == Status::error);
}

void presentation_boundaries() {
    DtsUhdDirectoryProbe probe;
    std::vector<Presentation> group;
    for (unsigned i = 0; i < 32; ++i) {
        const auto all = (1u << i) - 1;
        auto& last = group.emplace_back();
        last.dependencies = last.explicit_lists = all;
        for (unsigned k = 0; k < i; ++k) last.object_masks[k] = UINT32_MAX - (32 * i + k);
        const auto data = frame(true, {{1, 2, 3}}, {{11, 0x40, {9}}}, true, 512, 2, 0, group, true);
        const auto result = probe.probe_frame(data);
        CHECK(result.status == Status::frame_ready && result.frame.presentations.size() == i + 1);
        for (unsigned n = 0; n <= i; ++n) {
            const auto& p = result.frame.presentations[n];
            CHECK(p.dependencies == group[n].dependencies && p.explicit_lists == group[n].explicit_lists);
            CHECK(p.object_masks == group[n].object_masks);
        }
        CHECK(result.frame.audio.size() == 1 && result.frame.audio[0].index == 11);
        CHECK(result.frame.audio[0].bytes.data() == data.data() + data.size() - 1);
        CHECK((data.size() - 1) % 4 == 0);
    }
    // A prediction updates the final dependency and changes the audio ID.
    // Until the last byte arrives neither change may escape into the next AU.
    const auto previous = group[31].object_masks[30];
    group[31].updates = 1u << 30;
    group[31].object_masks[30] = 0x80000000u;
    const auto data = frame(false, {{1}}, {{11, 0x41, {2, 3}}}, true, 512, 2, 0, group);
    group[31].updates = 0;
    const auto hold = frame(false, {}, {{11, 0x41, {1}, false}}, false, 512, 2, 0, group);
    const auto partial = probe.probe_frame(std::span(data).first(data.size() - 1));
    CHECK(partial.status == Status::need_more && partial.required_bytes == data.size());
    const auto before = probe.probe_frame(hold);
    CHECK(before.frame.presentations.at(31).object_masks[30] == previous && before.frame.audio.at(0).id == 0x40);
    CHECK(probe.probe_frame(data).status == Status::frame_ready);
    const auto after = probe.probe_frame(hold);
    CHECK(after.frame.presentations.at(31).object_masks == group[31].object_masks && after.frame.audio.at(0).id == 0x41);
    auto corrupted = data;
    corrupted[data.size() - 3] ^= 1; // Metadata CRC, after all explicit lists.
    CHECK(probe.probe_frame(corrupted).status == Status::error);
    CHECK(probe.probe_frame(hold).status == Status::error);

    // Selection is a playback decision. Preserve the signalled flags.
    for (unsigned n : {1u, 4u}) {
        const std::vector<Presentation> unavailable(n, Presentation{false});
        const auto fresh = probe.probe_frame(frame(true, {}, {}, false, 512, 2, 0, unavailable));
        CHECK(fresh.status == Status::frame_ready && fresh.frame.presentations.size() == n);
        for (const auto& p : fresh.frame.presentations)
            CHECK(!p.selectable && !p.dependencies && !p.explicit_lists);
    }
}

void index_lifetime() {
    const auto first = frame(true, {{1, 2}}, {{5, 0x40, {3}}, {255, 0x41, {4}}}, true);
    const auto inherit = frame(false, {}, {{255, 0x41, {5}, false}});
    const auto change = frame(false, {{1}}, {{255, 0x40, {7}}, {1, 0x41, {8}}}, true);
    DtsUhdDirectoryProbe probe;
    CHECK(probe.probe_frame(first).status == Status::frame_ready);
    CHECK(probe.probe_frame(std::span(change).first(change.size() - 1)).status == Status::need_more);
    CHECK(probe.probe_frame(inherit).frame.audio.at(0).id == 0x41);
    const auto update = probe.probe_frame(change);
    CHECK(update.status == Status::frame_ready && update.frame.metadata.at(0).bytes.size() == 1);
    CHECK(probe.probe_frame(inherit).frame.audio.at(0).id == 0x40);
    // The previous frame omitted index 1; a new appearance must signal the ID.
    CHECK(probe.probe_frame(frame(false, {}, {{1, 0x41, {9}, false}})).status == Status::error);
    CHECK(probe.probe_frame(inherit).status == Status::error);
    CHECK(probe.probe_frame(first).status == Status::frame_ready);
    probe.reset();
    CHECK(probe.probe_frame(inherit).status == Status::error);
}

void malformed() {
    const auto reject = [](const Bytes& bytes) {
        const auto result = DtsUhdDirectoryProbe{}.probe_frame(bytes);
        CHECK(result.status == Status::error && result.consumed_bytes == 0);
        CHECK(result.frame.metadata.empty() && result.frame.audio.empty());
    };
    for (unsigned pos : {19U, 21U, 22U, 25U}) {
        auto bad = timed;
        bad[pos] ^= 1; // FTOC alignment, FTOC CRC, metadata, metadata CRC.
        reject(bad);
    }
    // Isolate control fields with a fresh CRC over the modified header.
    const auto altered = [&](unsigned pos, unsigned mask) {
        uhd_fixture::Bits b;
        b.data.assign(timed.begin(), timed.begin() + 20);
        b.data[pos] ^= static_cast<std::uint8_t>(mask);
        b.crc();
        b.data.insert(b.data.end(), timed.begin() + 22, timed.end());
        reject(b.data);
    };
    altered(4, 2);    // Full channel-based mix.
    altered(5, 4);    // Major version 3.
    altered(6, 8);    // Reserved base duration.
    altered(7, 0x40); // Unused clock.
    altered(19, 0x10); // Peak bit rate smoothing.
    // Valid checksum, 33 nonselectable presentations, then no chunks.
    reject({0x40, 0x41, 0x1b, 0xf2, 0x3d, 0x00, 0x10, 0x3a, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2a, 0x6d});
    // The last dependency list flag and the 32-bit mask run past the FTOC.
    reject({0x40, 0x41, 0x1b, 0xf2, 0x49, 0x00, 0x10, 0x3a, 0x80, 0x00,
            0x00, 0x00, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xe6, 0xb9});
    reject({0x40, 0x41, 0x1b, 0xf2, 0x2d, 0x00, 0x10, 0x28, 0x7f, 0xf0, 0x3b, 0x4a});
    // Valid FTOC CRC but no room for the end of the time code or the PBR flag.
    reject({0x40, 0x41, 0x1b, 0xf2, 0x34, 0x03, 0xf5, 0x3f, 0x13, 0x57, 0x9b, 0xd0, 0x06, 0xe9});
    reject({0x40, 0x41, 0x1b, 0xf2, 0x31, 0x00, 0x10, 0x10, 0x70, 0x04, 0x01, 0xe2, 0x17, 0x00});
    reject(frame(true, {{}}, {}, true)); // Only the checksum, no metadata ID.
    reject(frame(true, {Bytes(32768)}, {}));
    reject(frame(true, {}, {{1, 1, {}}}));
    reject(frame(true, {}, {{1, 1, Bytes(65536)}}));
    reject(frame(true, {}, {{1, 0, {}}, {1, 1, {1}}}));
    reject(frame(true, {}, {{256, 1, {1}}}));
    reject(frame(true, {}, {{1, 256, {1}}}));
    reject(frame(true, std::vector<Bytes>(256, {1}), {}));
    reject(frame(true, {}, std::vector<Audio>(256, {0, 0, {}})));

    DtsUhdDirectoryProbe probe;
    CHECK(probe.probe_frame(timed).status == Status::frame_ready);
    auto bad = predictive;
    bad[10] ^= 1;
    CHECK(probe.probe_frame(bad).status == Status::error);
    CHECK(probe.probe_frame(predictive).status == Status::error);
}

void maximum_fields() {
    std::vector<Bytes> metadata(255, {1});
    metadata.back().resize(32765);
    std::vector<Audio> audio;
    for (unsigned i = 1; i <= 255; ++i) audio.push_back({i, i, {0x33}});
    audio.back().bytes.resize(65535, 0x44);
    const auto bytes = frame(true, metadata, audio, true, 1024);
    const auto result = DtsUhdDirectoryProbe{}.probe_frame(bytes);
    CHECK(result.status == Status::frame_ready && result.consumed_bytes == bytes.size());
    CHECK(result.frame.samples == 1024 && result.frame.sample_rate == 48000);
    CHECK(result.frame.metadata.size() == 255 && result.frame.audio.size() == 255);
    CHECK(result.frame.metadata.back().bytes.size() == 32765);
    CHECK(result.frame.audio.back().bytes.size() == 65535 && result.frame.audio.back().id == 255);
    CHECK(result.frame.audio.back().bytes.back() == 0x44);
}

} // namespace

int main() try {
    incremental();
    presentation_lists();
    presentation_boundaries();
    index_lifetime();
    malformed();
    maximum_fields();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

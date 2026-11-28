// SPDX-License-Identifier: Apache-2.0
#include "../src/backends/joc_payload_selection.hpp"
#include "fixtures/ffmpeg/mono_frame.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa;
using Bytes = std::vector<std::uint8_t>;

void check(bool condition, const char* expression, int line) {
    if (!condition) throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check(static_cast<bool>(expr), #expr, __LINE__)

Bytes concat(Bytes first, const Bytes& second) {
    first.insert(first.end(), second.begin(), second.end());
    return first;
}

struct Payload {
    unsigned id;
    unsigned value;
    std::optional<unsigned> group = 2, offset{}, duration{};
    bool aligned = true, codec = true, discard = false;
    unsigned duplication = 0, priority = 0, processing = 0;
};

const Payload oamd{11, 0x6b}, joc{14, 0x97}, unrelated{23, 0xa5};

// TS 102 366 H.2.1. Each test payload carries one distinguishable byte.
Bytes container(std::initializer_list<Payload> payloads) {
    Bytes out(16 + 16 * payloads.size());
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        eac3_fixture::write(out, pos, width, value);
        pos += width;
    };
    put(16, 0x5838);
    put(16, 0);
    put(5, 3); // Version 0, key 3.
    for (const auto& p : payloads) {
        put(5, p.id);
        put(1, p.offset.has_value());
        if (p.offset) { put(11, *p.offset); put(1, 0); }
        put(1, p.duration.has_value());
        if (p.duration) put(12, *p.duration << 1);
        put(1, p.group.has_value());
        if (p.group) put(3, *p.group << 1);
        put(1, p.codec);
        if (p.codec) put(8, 0x5a);
        put(1, p.discard);
        if (!p.discard) {
            if (!p.offset) {
                put(1, p.aligned);
                if (p.aligned) put(2, p.duplication);
            }
            if (p.offset || p.aligned) {
                put(5, p.priority);
                put(2, p.processing);
            }
        }
        put(9, 2); // variable_bits(8), size = 1.
        put(8, p.value);
    }
    put(5, 0);
    put(4, 5); // 8 primary and 8 secondary protection bits.
    put(8, 0x6d);
    put(8, 0xe3);
    out.resize((pos + 7) / 8);
    eac3_fixture::write(out, 16, 16, static_cast<unsigned>(out.size() - 4));
    return out;
}

unsigned byte_at(const Bytes& bytes, std::size_t bit) {
    unsigned v = 0;
    for (unsigned i = 0; i < 8; ++i)
        v = (v << 1) | ((bytes.at((bit + i) / 8) >> (7 - (bit + i) % 8)) & 1u);
    return v;
}

unsigned first_byte(BitRange range) {
    auto reader = BitReader::from_range(range);
    std::uint64_t value{};
    CHECK(reader && reader->read(8, value));
    return static_cast<unsigned>(value);
}

Bytes frame_with_aux(const Bytes& field, bool dependent = false, int blocks = 6) {
    auto frame = eac3_fixture::mono_frame(blocks, false, false, dependent);
    if (field.empty()) return frame.bytes;
    auto& bytes = frame.bytes;
    bytes.resize(bytes.size() + field.size() + 8);
    if (bytes.size() % 2) bytes.push_back(0);
    eac3_fixture::write(bytes, 21, 11, bytes.size() / 2 - 1);
    const int footer = static_cast<int>(bytes.size()) * 8 - 32;
    const int count = static_cast<int>(field.size()) * 8 + 3;
    for (std::size_t i = 0; i < field.size(); ++i)
        eac3_fixture::write(bytes, footer - count + static_cast<int>(8 * i), 8, field[i]);
    eac3_fixture::write(bytes, footer, 14, count);
    eac3_fixture::write(bytes, footer + 14, 1, 1);
    eac3_fixture::update_crc(bytes);
    return bytes;
}

Bytes frame_with_skip(const Bytes& field, int& source_bit) {
    const auto frame = eac3_fixture::mono_frame(6, true, false);
    const auto skip = frame.skips.at(2);
    auto bytes = frame.bytes;
    bytes.resize(bytes.size() + field.size() + (field.size() % 2));
    eac3_fixture::write(bytes, 21, 11, bytes.size() / 2 - 1);
    eac3_fixture::write(bytes, skip.offset - 9, 9, field.size());
    const auto end = skip.offset + static_cast<int>(8 * field.size());
    for (int pos = skip.offset + skip.count; pos < frame.audio_end; ++pos) {
        const auto bit = (frame.bytes[pos / 8] >> (7 - pos % 8)) & 1;
        eac3_fixture::write(bytes, end + pos - skip.offset - skip.count, 1, bit);
    }
    for (std::size_t i = 0; i < field.size(); ++i)
        eac3_fixture::write(bytes, skip.offset + static_cast<int>(8 * i), 8, field[i]);
    eac3_fixture::update_crc(bytes);
    source_bit = skip.offset;
    return bytes;
}

JocPayloadSelection select_au(const Bytes& au) {
    FfmpegEac3Decoder decoder({}, 19, -53);
    auto decoded = decoder.decode(au, 7, 4000);
    CHECK(decoded && !decoded.frames.empty());
    auto selection = select_joc_payloads(decoded.frames.front());
    CHECK((selection.status == JocCarrierStatus::ok) == selection.pair.has_value());
    if (selection.pair) CHECK(selection.pair->scene == decoded.frames.front().scene);
    decoder.reset(20, 0);
    return selection;
}

void placement() {
    using S = JocCarrierStatus;
    const auto both = container({oamd, joc});
    const auto single_o = container({oamd}), single_j = container({joc});
    const auto status = [](const Bytes& field) { return select_au(frame_with_aux(field)).status; };
    CHECK(status(container({unrelated})) == S::missing_both);
    CHECK(status(single_o) == S::missing_joc && status(single_j) == S::missing_oamd);
    CHECK(status(concat(single_o, single_j)) == S::split_containers);
    CHECK(status(concat(both, single_o)) == S::duplicate_oamd);
    CHECK(status(container({joc, oamd, joc})) == S::duplicate_joc);
    auto other_o = oamd, other_j = joc;
    other_o.group = other_j.group = 0;
    CHECK(status(concat(both, container({other_j, other_o}))) == S::ambiguous_payloads);
    CHECK(status(container({other_j, oamd})) == S::different_groups);
    other_j.group.reset();
    CHECK(status(container({other_j, other_o})) == S::missing_group);
    other_o.group.reset();
    CHECK(status(container({other_o, other_j})) == S::missing_group);

    const auto primary = frame_with_aux(both);
    // A dependent with no observer events is still the final selected syncframe.
    CHECK(select_au(concat(primary, frame_with_aux({}, true))).status == S::wrong_owner);
    CHECK(select_au(concat(frame_with_aux(single_o), frame_with_aux(single_j, true))).status == S::split_owners);
    const auto prefix = container({unrelated});
    const auto fields = concat(prefix, container({joc, unrelated, oamd}));
    auto dep = frame_with_aux(fields, true);
    auto swapped = dep;
    for (std::size_t i = 0; i < swapped.size(); i += 2) std::swap(swapped[i], swapped[i + 1]);
    auto selected = select_au(concat(primary, swapped));
    CHECK(selected.status == S::ok);
    const auto& pair = *selected.pair;
    const auto& blob = pair.scene->data().blobs.at(pair.region_index);
    CHECK(pair.region_kind == Eac3RegionKind::auxiliary && pair.block_index == -1);
    CHECK(pair.stream_type == Eac3StreamType::dependent && pair.substream_id == 0);
    CHECK(blob.word_swapped && blob.source_bit_offset % 8 == 5 && blob.access_unit == 7);
    CHECK(blob.source_byte_offset == 4000 + primary.size());
    CHECK(pair.container_start_bit == prefix.size() * 8 && pair.container.key_id == 3);
    CHECK(pair.oamd().id == 11 && pair.joc().id == 14 && pair.oamd().config.group_id == 2);
    CHECK(pair.oamd().data.bytes.data() == blob.bytes.data());
    CHECK(pair.scene->data().info.start_sample == -53 && pair.scene->data().info.epoch == 19);
    CHECK(pair.container.payloads.size() == 3 && pair.container.payloads[1].id == unrelated.id);
    for (const auto& p : pair.container.payloads) {
        const auto value = first_byte(p.data);
        CHECK(value == byte_at(dep, blob.source_bit_offset + p.data.start_bit));
        CHECK(value == (p.id == 11 ? oamd.value : p.id == 14 ? joc.value : unrelated.value));
    }
    CHECK(pair.container.protection.verification == EmdfProtectionVerification::unverified);
    CHECK(first_byte(pair.container.protection.primary) == 0x6d);
    CHECK(first_byte(pair.container.protection.secondary) == 0xe3);
    CHECK(pair.strict_wrapper() && pair.signal_timing() == JocCarrierTiming::frame);

    int skip_bit = 0;
    const auto skip = frame_with_skip(fields, skip_bit);
    auto matching = select_au(skip);
    CHECK(matching.status == S::ok);
    const auto& s = *matching.pair;
    const auto& skip_blob = s.scene->data().blobs.at(s.region_index);
    CHECK(s.region_kind == Eac3RegionKind::skip && s.block_index == 2);
    CHECK(skip_blob.source_bit_offset == static_cast<unsigned>(skip_bit) && skip_bit % 8 != 0);
    CHECK(byte_at(skip, skip_bit + s.joc().data.start_bit) == joc.value);
    CHECK(first_byte(s.oamd().data) == oamd.value);
}

void applicability() {
    using T = JocCarrierTiming;
    const auto select = [](Payload o, Payload j) {
        auto result = select_au(frame_with_aux(container({o, j})));
        CHECK(result.status == JocCarrierStatus::ok);
        return *result.pair;
    };
    auto o = oamd, j = joc;
    o.codec = j.codec = false;
    o.aligned = false;
    auto p = select(o, j);
    CHECK(!p.strict_wrapper() && p.signal_timing() == T::frame);
    CHECK(!p.oamd().config.sample_offset && p.oamd().config.frame_aligned == false);
    CHECK(!p.joc().config.sample_offset && p.joc().config.frame_aligned == true);
    CHECK(!p.joc().config.codec_data && !p.oamd().config.codec_data);
    o = oamd;
    j = joc;
    o.offset = 1600;
    p = select(o, j);
    CHECK(p.strict_wrapper() && p.signal_timing() == T::frame);
    CHECK(p.oamd().config.sample_offset == 1600 && !p.oamd().config.frame_aligned);
    CHECK(p.joc().config.frame_aligned == true && !p.joc().config.sample_offset);
    o.duration = 17;
    p = select(o, j);
    CHECK(!p.strict_wrapper() && p.oamd().config.duration == 17 && p.signal_timing() == T::frame);
    j.offset = 19;
    p = select(o, j);
    CHECK(p.joc().config.sample_offset == 19 && p.signal_timing() == T::shifted_joc);
    j.offset = o.offset;
    CHECK(select(o, j).signal_timing() == T::shifted_joc);
    j.offset.reset();
    j.duration = 64;
    p = select(oamd, j);
    CHECK(!p.strict_wrapper() && p.signal_timing() == T::partial_joc && p.joc().config.duration == 64);
    j.duration = 1536;
    CHECK(select(oamd, j).signal_timing() == T::frame);
    j.duration = 1600;
    CHECK(select(oamd, j).signal_timing() == T::partial_joc);
    const auto short_frame = frame_with_aux(container({oamd, joc}), false, 3);
    auto short_pair = select_au(concat(short_frame, short_frame));
    CHECK(short_pair.pair && short_pair.pair->signal_timing() == T::short_frame);
    o = oamd;
    o.discard = true;
    CHECK(!select(o, joc).strict_wrapper());
    o = oamd;
    o.duplication = 2;
    CHECK(!select(o, joc).strict_wrapper());
    o.duplication = 0;
    o.priority = 4;
    CHECK(!select(o, joc).strict_wrapper());
    o.priority = 0;
    o.processing = 1;
    CHECK(!select(o, joc).strict_wrapper());
}

// Optional fixed public corpus: Apple HLS example; iclforge DEE 5.1.4/7.1.4/9.1.6.
// These elementary streams each contain one complete independent syncframe per AU.
void corpus(const char* path, unsigned expected, unsigned config, unsigned rows) {
    std::ifstream stream(path, std::ios::binary);
    CHECK(stream);
    const Bytes bytes{std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    Eac3SyncframeReader reader(bytes);
    FfmpegEac3Decoder decoder;
    unsigned count = 0;
    while (reader.position() < bytes.size()) {
        const auto in = reader.next();
        CHECK(in.error == Eac3Error::none);
        auto decoded = decoder.decode(in.frame.bytes, count, in.byte_offset);
        CHECK(decoded && decoded.frames.size() == 1);
        const auto result = select_joc_payloads(decoded.frames.front());
        CHECK(result.status == JocCarrierStatus::ok);
        const auto& p = *result.pair;
        const auto& blob = p.scene->data().blobs.at(p.region_index);
        CHECK(blob.source_byte_offset == in.byte_offset && blob.access_unit == count);
        CHECK(p.oamd().config.group_id == 0 && p.joc().config.group_id == 0 && !p.strict_wrapper());
        CHECK(!p.oamd().config.codec_data && !p.joc().config.codec_data);
        CHECK(!p.oamd().config.sample_offset && !p.joc().config.sample_offset);
        CHECK(!p.oamd().config.duration && !p.joc().config.duration);
        CHECK(p.oamd().config.frame_aligned == false && p.joc().config.frame_aligned == true);
        CHECK(p.signal_timing() == JocCarrierTiming::frame);
        auto joc_bits = BitReader::from_range(p.joc().data).value();
        std::uint64_t value{};
        CHECK(joc_bits.read(3, value) && value == config);
        CHECK(joc_bits.read(6, value) && value + 1 == rows);
        CHECK(byte_at(bytes, in.byte_offset * 8 + blob.source_bit_offset + p.oamd().data.start_bit) ==
              first_byte(p.oamd().data));
        ++count;
    }
    CHECK(count == expected);
    std::printf("%u AUs, JOC config %u, %u rows: %s\n", count, config, rows, path);
}

} // namespace

int main(int argc, char** argv) {
    try {
        placement();
        applicability();
        CHECK(argc == 1 || argc == 5);
        if (argc == 5) {
            corpus(argv[1], 3076, 0, 15);
            corpus(argv[2], 63, 3, 11);
            corpus(argv[3], 38, 3, 11);
            corpus(argv[4], 50, 3, 15);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}

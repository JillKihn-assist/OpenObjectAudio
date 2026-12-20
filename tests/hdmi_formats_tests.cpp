// SPDX-License-Identifier: Apache-2.0
#include "../src/platform/hdmi_formats.hpp"
#include "../src/platform/wasapi_format.hpp"

#include "fixtures/dts_audio.hpp"
#include "fixtures/ffmpeg/mono_frame.hpp"

#include <ooa/transport.h>

#include <array>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa::hdmi;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Core Audio physical descriptors from https://github.com/mpv-player/mpv/issues/18783.
constexpr StreamFormat ac3{0x63616333, 0x4c, 48000, 48000, 48000, 2, 16, 4, 1536, 6144};
constexpr StreamFormat eac3{0x63632b33, 0x4c, 192000, 192000, 192000, 2, 16, 4, 6144, 24576};
constexpr StreamFormat mat{0x6d74632b, 0x4c, 768000, 768000, 768000, 2, 16, 4, 15360, 61440};

void format_identity() {
    CHECK(classify(ac3).kind == "ac3_iec60958");
    CHECK(classify(ac3).experimental_candidate == "ac3_48k");
    auto format = eac3;
    for (auto id : {0x63632b33u, 0x63642b33u, 0x63656333u}) {
        format.id = id;
        CHECK(classify(format).kind == "undocumented");
        CHECK(classify(format).experimental_candidate == "eac3_192k");
    }
    format = mat;
    for (auto id : {0x6d74632bu, 0x6d746374u}) {
        format.id = id;
        CHECK(classify(format).kind == "undocumented");
        CHECK(classify(format).experimental_candidate == "mat_768k");
    }
    // A codec ID or a coincident packet shape cannot identify a carrier.
    for (auto row : {ac3, eac3, mat}) {
        row.id = fourcc("lpcm");
        CHECK(classify(row).kind == "linear_pcm" && classify(row).experimental_candidate.empty());
        row.id = fourcc("ac-3");
        CHECK(classify(row).kind == "ac3" && classify(row).experimental_candidate.empty());
        row.id = fourcc("ec-3");
        CHECK(classify(row).kind == "eac3" && classify(row).experimental_candidate.empty());
        row.id = fourcc("mtc?");
        CHECK(classify(row).kind == "other" && classify(row).experimental_candidate.empty());
        row.id = row.rate == 48000 ? eac3.id : ac3.id;
        CHECK(classify(row).experimental_candidate.empty());
    }
}

void descriptor_mismatches() {
    for (auto field : {&StreamFormat::flags, &StreamFormat::channels, &StreamFormat::bits_per_channel,
                       &StreamFormat::bytes_per_frame, &StreamFormat::frames_per_packet,
                       &StreamFormat::bytes_per_packet}) {
        auto format = eac3;
        ++(format.*field);
        CHECK(classify(format).experimental_candidate.empty());
    }
    const StreamFormat same_throughput{mat.id, mat.flags, 192000, 192000, 192000, 8, 16, 16, 3840, 61440};
    CHECK(classify(same_throughput).experimental_candidate.empty());
}

void rate_selection() {
    auto format = eac3;
    format.rate = format.min_rate = format.max_rate = 176400;
    CHECK(classify(format).experimental_candidate.empty());
    format.max_rate = 192000;
    CHECK(classify(format).experimental_candidate.empty());
    format.rate = 0;
    CHECK(classify(format).experimental_candidate == "eac3_192k");
    format.max_rate = 191999;
    CHECK(classify(format).experimental_candidate.empty());
    format.max_rate = 384000;
    CHECK(classify(format).experimental_candidate == "eac3_192k");
    format.min_rate = 192001;
    CHECK(classify(format).experimental_candidate.empty());
    format.min_rate = 192000;
    CHECK(classify(format).experimental_candidate == "eac3_192k");
    format.max_rate = std::numeric_limits<double>::infinity();
    CHECK(classify(format).experimental_candidate.empty());
}
using Data = std::vector<std::uint8_t>;
using ooa::iec::Format;

ooa::iec::Inspection inspect(const Data& file) {
    std::istringstream input(std::string(file.begin(), file.end()));
    return ooa::iec::inspect_bursts(input);
}

Data pack(const ooa::Iec61937Result& packed) {
    CHECK(packed.error.empty());
    return packed.burst.bytes;
}

Data joined(Data first, const Data& second) {
    first.insert(first.end(), second.begin(), second.end());
    return first;
}

void corrupt(const Data& file, std::initializer_list<std::size_t> offsets) {
    auto copy = file;
    for (const auto offset : offsets) {
        copy.at(offset) ^= 1;
        CHECK(!inspect(copy).error.empty());
        copy.at(offset) ^= 1;
    }
    copy.pop_back();
    CHECK(!inspect(copy).error.empty());
}

void oversized_payload(Data period) {
    // Pd = 65528 bits or bytes. Even the longest period needs eight
    // zero bytes after the payload. Reject before reading past Pa..Pd.
    period[6] = 0xf8;
    period[7] = 0xff;
    std::istringstream input(std::string(period.begin(), period.end()));
    const auto result = ooa::iec::inspect_bursts(input);
    CHECK(!result.error.empty() && result.bytes == 0);
    CHECK(input.tellg() == 8);
}

void ac3_inspection() {
    auto frame = eac3_fixture::ac3_mono();
    const auto first = pack(ooa::pack_iec61937_ac3(frame));
    frame[5] |= 5; // Vary bsmod in the second period.
    const auto second = pack(ooa::pack_iec61937_ac3(frame));
    const auto file = joined(first, second);
    const auto result = inspect(file);
    CHECK(result.error.empty() && result.format == Format::ac3 && result.periods == 2);
    CHECK(result.rate_hz == 48000 && result.channels == 2 && result.bytes == file.size());
    CHECK(result.min_frames == 1536 && result.max_frames == 1536);
    CHECK(match(result, ac3) == Evidence::documented);
    CHECK(match(result, mat) == Evidence::no_match);
    CHECK(route(result, std::array{eac3, ac3}, std::array{ac3}) == Evidence::documented);
    CHECK(route(result, std::array{ac3}, {}) == Evidence::unknown);

    auto low = ac3;
    low.rate = low.min_rate = low.max_rate = 44100;
    frame[4] = 0x40; // 32 kb/s, 44.1 kHz, 69 words.
    frame.resize(138);
    const auto next = pack(ooa::pack_iec61937_ac3(frame));
    CHECK(match(inspect(next), low) == Evidence::documented);
    CHECK(match(result, low) == Evidence::no_match);
    const auto changed = inspect(joined(file, next));
    CHECK(!changed.error.empty() && changed.bytes == file.size());

    CHECK(!inspect({}).error.empty());
    CHECK(!inspect(joined(file, {0x72, 0xf8})).error.empty());
    oversized_payload(first);
    corrupt(file, {0, 3, 4, 5, 6, 7, 8, 500, 6144 + 4, 6144 + 5, 6144 + 6, 6144 + 9, file.size() - 1});
}

void eac3_inspection() {
    const auto plain = pack(ooa::pack_iec61937_ac3(eac3_fixture::mono_frame(6, false, false).bytes));
    const auto joc = pack(ooa::pack_iec61937_ac3(eac3_fixture::mono_with_joc_oamd()));
    const auto result = inspect(joined(plain, joc));
    CHECK(result.error.empty() && result.format == Format::eac3 && result.periods == 2);
    CHECK(result.rate_hz == 192000 && result.channels == 2 && result.bytes == 49152);
    CHECK(match(result, eac3) == Evidence::experimental);
    CHECK(match(result, ac3) == Evidence::no_match);

    auto pcm = eac3, raw = eac3, other = eac3;
    pcm.id = fourcc("lpcm");
    raw.id = fourcc("ec-3");
    other.id = fourcc("cec3");
    CHECK(route(result, std::array{eac3}, std::array{other}) == Evidence::no_match);
    CHECK(route(result, std::array{eac3, other}, std::array{other}) == Evidence::experimental);
    CHECK(route(result, std::array{eac3}, std::array{pcm}) == Evidence::no_match);
    CHECK(route(result, std::array{pcm}, std::array{pcm}) == Evidence::pcm_only);
    CHECK(route(result, std::array{raw}, std::array{raw}) == Evidence::no_match);
    auto range = other;
    range.rate = 0;
    range.min_rate = 32000;
    CHECK(route(result, std::array{range}, std::array{other}) == Evidence::experimental);
    range.max_rate = 176400;
    CHECK(route(result, std::array{range}, std::array{other}) == Evidence::no_match);

    auto short_frame = eac3_fixture::mono_frame(3, false, false).bytes;
    eac3_fixture::write(short_frame, 53, 1, 1);
    const auto pair = pack(ooa::pack_iec61937_ac3(joined(short_frame, short_frame)));
    CHECK(inspect(pair).error.empty());
    CHECK(!inspect(joined(pair, joc)).error.empty());
    CHECK(!inspect(joined(joc, pack(ooa::pack_iec61937_ac3(eac3_fixture::ac3_mono())))).error.empty());
    oversized_payload(joc);
    corrupt(joc, {4, 6, 7, 8, 9, 10, 24575});
}

void dts_inspection() {
    auto core = dts_fixture::core(193);
    const auto odd = pack(ooa::pack_iec61937_dts_core(core));
    core[5] = 31 << 2;
    const auto longer = pack(ooa::pack_iec61937_dts_core(core));
    const auto result = inspect(joined(odd, longer));
    CHECK(result.error.empty() && result.format == Format::dts_core && result.periods == 2);
    CHECK(result.min_frames == 512 && result.max_frames == 1024);
    CHECK(result.access_units == 2 && result.carrier_frames() == 512 + 1024);
    CHECK(route(result, std::array{ac3}, std::array{ac3}) == Evidence::unknown);
    corrupt(odd, {4, 6, 8, 200, odd.size() - 1});
    oversized_payload(odd);
    oversized_payload(longer);
    core[5] = 63 << 2;
    oversized_payload(pack(ooa::pack_iec61937_dts_core(core)));

    const auto unit = joined(dts_fixture::core(1024), dts_fixture::exss(2, 16, true));
    const auto file = pack(ooa::pack_iec61937_dts_hd(unit));
    const auto hd = inspect(file);
    CHECK(hd.error.empty() && hd.format == Format::dts_hd && hd.rate_hz == 192000 && hd.channels == 8);
    CHECK(!packet_view(hd));
    CHECK(route(hd, std::array{mat}, std::array{mat}) == Evidence::unknown);
    corrupt(file, {4, 5, 6, 8, 17, 18, 19, 20, file.size() - 1});
    oversized_payload(file);

    const auto fragment = [](unsigned samples, bool declare) {
        auto frame = dts_fixture::core();
        frame[5] = static_cast<std::uint8_t>((samples / 32 - 1) << 2);
        const auto exss = dts_fixture::exss(2, 16, true, false, samples, declare);
        return pack(ooa::pack_iec61937_dts_hd(joined(frame, exss)));
    };
    const auto prefix = joined(file, fragment(512, false));
    const auto inherited = fragment(1024, false);
    const auto mismatch = inspect(joined(prefix, inherited));
    CHECK(mismatch.error == "dts_substream_duration_mismatch" && mismatch.bytes == prefix.size());
    CHECK(mismatch.periods == 2 && mismatch.carrier_frames() == 2 * 2048);
    const auto declared = fragment(1024, true);
    oversized_payload(declared);
    const auto changed = inspect(joined(joined(prefix, declared), inherited));
    CHECK(changed.error.empty() && changed.periods == 4 && changed.access_units == 4);
    CHECK(changed.carrier_frames() == 2 * 2048 + 2 * 4096);
    CHECK(changed.min_frames == 2048 && changed.max_frames == 4096);
}

// Simulate a host staging complete callback buffers before handing them to
// the device. The queue clock counts prefetched frames, including any carry.
void mat_callbacks(const ooa::iec::Inspection& input, const Data& reference, const std::vector<Data>& units) {
    ooa_transport_api_v1 api{};
    CHECK(ooa_transport_get_api(1, 1, sizeof(api), &api) == OOA_TRANSPORT_OK);
    ooa_transport* handle{};
    CHECK(api.create(OOA_TRANSPORT_TRUEHD_MAT, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 3) == OOA_TRANSPORT_OK);
    ooa_transport_result result{};
    const auto submit = [&] {
        for (const auto& unit : units)
            CHECK(api.push(handle, unit.data(), static_cast<std::uint32_t>(unit.size()), &result) == OOA_TRANSPORT_OK);
    };

    const auto stride = 2u * input.channels;
    std::size_t pending{}, delivered{};
    Data staging, output;
    const auto prepare = [&](unsigned max_bytes) {
        staging.resize(max_bytes + stride - 1);
        output.resize(max_bytes);
        pending = delivered = 0;
    };
    const auto transfer = [&](unsigned bytes) -> ooa_transport_status {
        if (pending < bytes) {
            ooa_transport_delivery block{};
            const auto demand = queue_read_bytes(input, bytes - pending);
            CHECK(demand + pending <= staging.size());
            const auto status = api.read_output(handle, staging.data() + pending,
                                                static_cast<std::uint32_t>(demand), &block);
            if (status != OOA_TRANSPORT_OK) return status;
            CHECK(block.carrier_rate_hz == input.rate_hz && block.carrier_channels == input.channels);
            CHECK(block.first_carrier_frame * stride == delivered + pending);
            pending += block.byte_count;
            if (pending < bytes) return OOA_TRANSPORT_NEED_INPUT;
        }
        std::memcpy(output.data(), staging.data(), bytes);
        pending -= bytes;
        std::memmove(staging.data(), staging.data() + bytes, pending);
        CHECK(delivered + bytes <= reference.size());
        CHECK(std::memcmp(output.data(), reference.data() + delivered, bytes) == 0);
        delivered += bytes;
        return OOA_TRANSPORT_OK;
    };

    // Core Audio two-word frames. Successive callbacks split a carrier frame.
    submit();
    CHECK(api.finish(handle, &result) == OOA_TRANSPORT_OK);
    prepare(257 * mat.bytes_per_frame);
    CHECK(queue_read_bytes(input, output.size()) == 1040);
    for (unsigned i = 0; i < 90; ++i) {
        CHECK(transfer(257 * mat.bytes_per_frame) == OOA_TRANSPORT_OK && pending == 12);
        CHECK(transfer(255 * mat.bytes_per_frame) == OOA_TRANSPORT_OK && !pending);
    }
    CHECK(delivered == reference.size());
    CHECK(transfer(257 * mat.bytes_per_frame) == OOA_TRANSPORT_END);

    // Disconnect with a partial carrier frame retained. A fresh route
    // starts at the preamble and resets both clocks.
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    submit();
    prepare(257 * mat.bytes_per_frame);
    CHECK(transfer(257 * mat.bytes_per_frame) == OOA_TRANSPORT_OK && pending == 12);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);

    // WASAPI exclusive event mode, simulated GetBufferSize = 2,304 frames.
    // The fourth event needs the tail from finish before a full submission.
    const auto wave = ooa::wasapi::describe(input, {48000, 3});
    const unsigned bytes = 2304 * ooa::iec::word(wave, 12);
    prepare(bytes);
    submit();
    for (unsigned i = 0; i < 3; ++i) CHECK(transfer(bytes) == OOA_TRANSPORT_OK);
    const auto last = output;
    CHECK(transfer(bytes) == OOA_TRANSPORT_NEED_INPUT && pending == 768 * stride);
    CHECK(output == last && delivered == 3 * bytes);
    CHECK(api.finish(handle, &result) == OOA_TRANSPORT_OK);
    CHECK(transfer(bytes) == OOA_TRANSPORT_OK);
    CHECK(transfer(bytes) == OOA_TRANSPORT_OK);
    CHECK(transfer(bytes) == OOA_TRANSPORT_END && !pending && delivered == reference.size());
    api.destroy(handle);
}

void mat_inspection() {
    // Synthetic two-channel major from truehd_probe.py. input_timing = -40.
    Data major{
        0x80,0x1b,0xff,0xd8,0xf8,0x72,0x6f,0xba,0x00,0x07,0x80,0x0f,0xb7,0x52,0x00,0x00,
        0x00,0x00,0x8c,0x7f,0x10,0x14,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x4c,0xa0,
        0x20,0x0a,0xf1,0xea,0x00,0x00,0x01,0x10,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x02,0xd2,0x80,0xf3,0xd8};
    ooa::TruehdMatPacker packer;
    std::vector<Data> units{major};
    Data file;
    const auto append = [&](const ooa::TruehdMatResult& result) {
        CHECK(result.error.empty());
        for (const auto& burst : result.bursts)
            file.insert(file.end(), burst.bytes.begin(), burst.bytes.end());
    };
    const auto minor = [&](unsigned timing) {
        // 820 bytes with a single unprotected substream.
        Data au{0x01,0x9a,std::uint8_t(timing >> 8),std::uint8_t(timing),0x41,0x97};
        unsigned parity = 15;
        for (auto c : au) parity ^= c ^ (c >> 4);
        au[0] |= std::uint8_t(parity << 4);
        au.resize(820, 0xa1);
        append(packer.push(au));
        units.push_back(std::move(au));
    };
    append(packer.push(major));
    minor(437);  // Intersects the middle marker.
    minor(1879); // Closes two periods and continues into a third.
    append(packer.finish());
    const auto result = inspect(file);
    CHECK(result.error.empty() && result.format == Format::truehd_mat && result.periods == 3);
    CHECK(result.rate_hz == 192000 && result.channels == 8 && result.min_frames == 3840);
    const auto view = packet_view(result);
    CHECK(view && view->frames * 4 == 61440 && view->rate_hz == 768000);
    CHECK(view->frames * result.rate_hz == result.min_frames * view->rate_hz);
    CHECK(route(result, std::array{mat}, std::array{mat}) == Evidence::experimental);
    mat_callbacks(result, file, units);
    corrupt(file, {5, 6, 8, 28, 33, 30716, 61416, 61440 + 6, 61440 + 30716, file.size() - 1});
    file.resize(2 * 61440);
    CHECK(!inspect(file).error.empty()); // Whole period, incomplete last AU.
    file.clear();
    packer.reset();
    major[8] = 0x80; major[30] = 0xc9; major[31] = 0x9f;
    append(packer.push(major));
    append(packer.finish());
    const auto low = inspect(file);
    CHECK(low.error.empty() && low.rate_hz == 176400);
    CHECK(match(low, mat) == Evidence::no_match);
    auto alternate = mat;
    alternate.rate = alternate.min_rate = alternate.max_rate = 705600;
    CHECK(match(low, alternate) == Evidence::no_match);
    // A range containing both rates cannot extend the observed MAT profile.
    alternate.rate = 0;
    alternate.max_rate = 768000;
    CHECK(match(result, alternate) == Evidence::experimental);
    CHECK(match(low, alternate) == Evidence::no_match);
}
} // namespace

int main() try {
    format_identity();
    descriptor_mismatches();
    rate_selection();
    ac3_inspection();
    eac3_inspection();
    dts_inspection();
    mat_inspection();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

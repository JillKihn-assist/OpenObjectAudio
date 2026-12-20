// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_hd.hpp>

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace ooa;
using Data = std::vector<std::uint8_t>;
using Kind = DtsHdComponentKind;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Self-authored navigation vectors, CRCs computed separately with binascii.crc_hqx.
// Payload bytes exercise boundaries only. They carry no playable audio.
Data lossless() {
    return {
        // ExSS 0, stereo 48 kHz, one mode-1 asset. XLL starts four bytes into the asset.
        0x64, 0x58, 0x20, 0x25, 0x00, 0x03, 0xe0, 0x08, 0xf8, 0x00, 0x80, 0x80,
        0x09, 0xc1, 0x60, 0x3f, 0x00, 0x70, 0x80, 0x80, 0x13, 0xc0, 0x30, 0x00,
        0x23, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x43,
        0xaa, 0xbb, 0xcc, 0xdd,
        // Common header (36-byte XLL frame), one channel set, two 256-sample segments.
        0x41, 0xa2, 0x95, 0x47, 0x00, 0xc3, 0x91, 0x80, 0xc0, 0xc0, 0xc0, 0x39, 0x12,
        0x02, 0x87, 0x7b, 0xf0, 0x2d, 0x80, 0x00, 0x00, 0x00, 0x4e, 0x88,
        // NAVI 2 + 3 bytes. A marker inside the coded bands cannot move the tail.
        0x12, 0xd3, 0x83, 0x02, 0x00, 0x08, 0x50, 0xee, 0x12, 0x34, 0x56, 0x78
    };
}

DtsHdFrame parse(const Data& bytes) {
    const auto result = parse_dts_hd(bytes);
    if (result.status != DtsHdStatus::frame_ready) throw std::runtime_error(std::string(result.error));
    return result.frame;
}

void reject(const Data& bytes) {
    const auto result = parse_dts_hd(bytes);
    CHECK(result.status == DtsHdStatus::error && !result.error.empty());
    CHECK(!result.frame.asset_count);
}

void xll_navigation() {
    auto data = lossless();
    for (std::size_t size = 0; size < data.size(); ++size) {
        const auto result = parse_dts_hd(std::span(data).first(size));
        CHECK(result.status == DtsHdStatus::need_input);
        CHECK(result.required_bytes > size && result.required_bytes <= data.size());
    }
    data[4] = 0xa5; // Operator field outside the ExSS CRC.
    data.push_back(0xff);
    const auto frame = parse(data);
    CHECK(frame.byte_count == 72 && frame.header_bytes == 32 && frame.static_fields);
    CHECK(frame.reference_clock == 48000 && frame.duration_samples == 512);
    CHECK(frame.asset_count == 1 && frame.presentation_count == 1);
    const auto& asset = frame.assets[0];
    CHECK(asset.sample_rate == 48000 && asset.channels == 2 && asset.pcm_bits == 16);
    CHECK(asset.one_to_one && asset.channel_mask == 2);
    CHECK(asset.coding_mode == 1 && asset.component_mask == 0x200 && asset.component_count == 1);
    CHECK(asset.xll_delay_frames == 2 && asset.xll_stream_id == 3);
    const auto& c = asset.components[0];
    CHECK(c.kind == Kind::xll && c.byte_offset == 32 && c.byte_count == 40);
    CHECK(c.sync_present && c.sync_offset == 4 && c.header_bytes == 13);
    const auto& x = asset.xll;
    CHECK(x.version == 1 && x.byte_count == 36 && x.channel_sets == 1 && x.segments == 2);
    CHECK(x.samples_per_segment == 256 && x.segment_size_bits == 4 && !x.has_core_residual);
    CHECK(x.navi_offset == 60 && x.navi_bytes == 3);
    CHECK(x.tail_offset == 68 && x.tail_bytes == 4);
    CHECK(x.aligned_tail_word == 0x12345678);

    // Zero all four activity bits, keeping bSpkrMaskEnabled set and
    // the ExSS CRC valid. Omitting the mask is a distinct encoding.
    auto empty = data;
    empty[18] = 0;
    empty[30] = 0xb2; empty[31] = 0xe2;
    reject(empty);
    auto inferred = data;
    const Data descriptor{0x60, 0x20, 0x04, 0xf0, 0x0c, 0x00, 0x08, 0xc0};
    std::copy(descriptor.begin(), descriptor.end(), inferred.begin() + 17);
    inferred[30] = 0xc9; inferred[31] = 0x25;
    const auto stereo = parse(inferred).assets[0];
    CHECK(!stereo.channel_mask && stereo.channels == 2 && stereo.xll.byte_count == 36);

    auto padded = data;
    padded[60] = 0x11; padded[61] = 0xe3; padded[62] = 0xe0; // Two 2-byte bands.
    CHECK(!parse(padded).assets[0].xll.aligned_tail_word); // Nonzero alignment byte.
    padded[67] = 0;
    const auto tail = parse(padded).assets[0].xll;
    CHECK(tail.aligned_tail_word == 0x12345678);
    CHECK(tail.aligned_tail_offset == 68 && tail.aligned_tail_bytes == 4);
    padded[60] = 0x13; padded[61] = 0xc3; padded[62] = 0xa2; // Three tail bytes remain.
    CHECK(!parse(padded).assets[0].xll.aligned_tail_word);

    // The ExSS contribution ends after the common header and a partial set.
    // Even when following bytes are readable they belong to another substream.
    data[7] = 0x06; data[8] = 0x78; data[12] = 0x04; data[20] = 0x09;
    data[30] = 0x05; data[31] = 0x58;
    const auto partial = parse(data);
    CHECK(partial.byte_count == 52 && partial.assets[0].xll.byte_count == 36);
    CHECK(!partial.assets[0].xll.navi_bytes && !partial.assets[0].xll.tail_bytes);
}

void core_residual() {
    // Core + XLL, one full channel and one channel relative to the Core.
    auto data = lossless();
    const std::uint8_t descriptor[]{
        0xa0, 0x3f, 0x00, 0x70, 0x80, 0x10, 0x08, 0x01, 0x3c, 0x03,
        0x00, 0x02, 0x30, 0x20, 0x00, 0x00, 0xf8, 0xa6
    };
    unsigned pos = 14;
    for (auto byte : descriptor) data[pos++] = byte;
    data[50] = 0x86; data[58] = 0x09; data[59] = 0x5b;
    const auto frame = parse(data);
    CHECK(frame.assets[0].component_mask == 0x201 && frame.assets[0].xll.has_core_residual);
}

void descriptor_tail() {
    // A three-bit initial delay leaves exactly one bit for the secondary
    // decoder flag in a 12-byte descriptor (TS 102 114 V1.3.1 §7.4.2).
    auto data = lossless();
    data[22] = 0x48; data[24] = 0x11; data[25] = 0x80;
    data[30] = 0x30; data[31] = 0x89;
    const auto primary = parse(data).assets[0];
    CHECK(!primary.mix.secondary && !primary.drc.revision);
    CHECK(primary.xll_delay_frames == 2 && primary.xll_stream_id == 3);
    data[25] = 0xc0; data[30] = 0x21; data[31] = 0xe1;
    CHECK(parse(data).assets[0].mix.secondary);

    data[22] = 0x64; data[24] = 8; data[30] = 0x19; data[31] = 0x58;
    reject(data); // Four-bit delay leaves no secondary flag.
    data = lossless();
    data[25] = 0x40; data[30] = 0x09; data[31] = 0x2b;
    reject(data); // Two-bit delay, Rev2 signalled with no version.
}

void higher_rate() {
    // 512 samples per segment at 48 kHz exceeds the first channel set's limit.
    auto single = lossless();
    single[44] = 0xc8; single[47] = 0x90; single[48] = 0xb3;
    reject(single);
    // The asset's maximum sample rate alone cannot lift that limit.
    single[16] = 0x40; single[30] = 0x33; single[31] = 0xfc;
    reject(single);
    single[52] = 0xf4; single[58] = 0x48; single[59] = 0x29;
    const auto fast = parse(single).assets[0];
    CHECK(fast.sample_rate == 96000 && fast.xll.samples_per_segment == 512);
    CHECK(fast.xll.aligned_tail_word == 0x12345678);
    single[44] = 0xf8; single[47] = 0x55; single[48] = 0x16;
    reject(single); // 32768 samples per segment exceeds the high-rate limit too.

    // A two-band set needs four NAVI entries. The two-entry CRC below
    // must not validate the shorter table or expose a marker in band data.
    auto data = lossless();
    data[16] = 0x80; data[30] = 0x4f; data[31] = 0x3d;
    data.resize(36);
    data.insert(data.end(), {
        0x41, 0xa2, 0x95, 0x47, 0x00, 0xc3, 0x91, 0x80, 0xc8, 0xc0, 0xc0, 0x90, 0xb3,
        0x03, 0x47, 0x7b, 0xf8, 0x2d, 0xa0, 0, 0, 0, 0, 0, 0, 0x1d, 0x9e,
        0x00, 0x01, 0x0d, 0x2e, 0x00, 0x02, 0x00, 0x08, 0x50
    });
    reject(data);
}

void invalid_sizes_and_protection() {
    // ExSS CRC, component sync, XLL common, channel-set and NAVI checksums.
    for (unsigned index : {30U, 36U, 48U, 59U, 62U}) {
        auto data = lossless();
        data[index] ^= 1;
        reject(data);
    }
    // Each malformed navigation field below has a new, valid header CRC.
    auto data = lossless();
    data[12] = 0x0a; data[13] = 0x01; data[30] = 0x90; data[31] = 0x3d;
    reject(data); // Asset larger than the ExSS data area.
    data = lossless();
    data[13] = 0xc0; data[30] = 0x08; data[31] = 0xa1;
    reject(data); // Descriptor ends before the navigation fields.
    data = lossless();
    data[20] = 0x14; data[21] = 0x40; data[30] = 0xbb; data[31] = 0x0b;
    reject(data); // Component larger than the asset.
    data = lossless();
    data[24] = 0x03; data[30] = 0x2d; data[31] = 0x4b;
    reject(data); // Sync offset zero, actual sync four bytes later.
    data = lossless();
    data[23] = 0x01; data[24] = 0x43; data[30] = 0xff; data[31] = 0x3a;
    reject(data); // Sync offset points at end of component.
    data = lossless();
    data[60] = 0xff; data[61] = 0xff; data[62] = 0;
    reject(data); // CRC-valid NAVI requests two bands of 16 bytes each.
}

void presentation_assets() {
    auto data = lossless();
    data[10] = 0xc0; data[11] = 0; data[30] = 0x37; data[31] = 0xe7;
    reject(data); // Presentation selects asset 7, only asset 0 is present.
    data[14] = 0x7c; data[30] = 0x85; data[31] = 0xba;
    reject(data); // Both IDs are 7, outside the single standalone asset range.

    // ExSS 0 supplemental LBR asset 1 mixed with an external primary asset 0.
    Data mix{
        0x64, 0x58, 0x20, 0x25, 0x00, 0x03, 0xe0, 0x04, 0xf8, 0x00, 0x81, 0xc0,
        0x20, 0x00, 0x70, 0x59, 0x0f, 0xc0, 0x10, 0x28, 0x00, 0x05, 0x42, 0x42,
        0x00, 0x1e, 0x08, 0x00, 0x00, 0x00, 0xd2, 0x9d,
        0x0a, 0x80, 0x19, 0x21, 1, 0, 0, 0
    };
    const auto f = parse(mix);
    CHECK(!f.index && f.asset_count == 1 && f.assets[0].index == 1);
    const auto& p = f.presentations[0];
    CHECK(p.asset_masks[0] == 3 && p.core_present && !p.core_substream && !p.core_asset);
    auto bad = mix;
    bad[10] = 0xc0; bad[30] = 0x5a; bad[31] = 0x43;
    reject(bad); // External primary plus missing supplemental asset 7.
    mix[26] = 0x09; mix[27] = 0xc0; mix[30] = 0x82; mix[31] = 0xde;
    reject(mix); // Backward-compatible Core points at missing asset 7.
}

void multiple_assets() {
    // Long ExSS 1 header. Two presentations, timestamp, one LR mix configuration.
    // First descriptor includes text, both downmixes, a remap, DRC and a mix matrix.
    Data data{
        0x64, 0x58, 0x20, 0x25, 0x00, 0x62, 0x06, 0x00, 0x27, 0x74, 0xc0, 0x00,
        0x00, 0x13, 0x24, 0x9b, 0x01, 0x01, 0x03, 0x80, 0x40, 0x00, 0x5e, 0x00,
        0x00, 0xe2, 0x31, 0x0b, 0x2b, 0x73, 0x3c, 0x01, 0x41, 0x42, 0xbb, 0x83,
        0xfd, 0x09, 0x64, 0x00, 0x82, 0xb2, 0x3e, 0x02, 0x38, 0x0a, 0x0d, 0xfe,
        0x08, 0x4a, 0x00, 0x00, 0x00, 0x00, 0x01, 0xc2, 0x00, 0x78, 0x01, 0xe0,
        0x1e, 0x00, 0x72, 0x1e, 0xc0, 0x24, 0x20, 0x01, 0xe0, 0x08
    };
    data.resize(258);
    data.insert(data.end(), {
        0xd9, 0x2a,
        0x65, 0x5e, 0x31, 0x5e, 0x2c, 0x00, 0x0c, 0x41, 0x8c, 0x00, 0x0b, 0xa1, 0, 0, 0, 0,
        0x47, 0x00, 0x4a, 0x03, 0x2c, 0x70, 0x00, 0x33, 0xf0, 0x00, 0xa2, 0x49, 0, 0, 0, 0,
        0x1d, 0x95, 0xf2, 0x62, 0x2c, 0x40, 0x01, 0x90, 0x00, 0x00, 0x2f, 0x1e, 0, 0, 0, 0,
        0x0a, 0x80, 0x19, 0x21, 1, 0, 0, 0
    });
    const auto f = parse(data);
    CHECK(f.index == 1 && f.byte_count == 316 && f.header_bytes == 260);
    CHECK(f.reference_clock == 44100 && f.duration_samples == 1024);
    CHECK(f.asset_count == 2 && f.presentation_count == 2);
    CHECK(f.presentations[0].substream_mask == 2 && f.presentations[0].asset_masks[1] == 1);
    const auto& p = f.presentations[1];
    CHECK(p.substream_mask == 3 && p.asset_masks[0] == 1 && p.asset_masks[1] == 3);
    CHECK(p.core_present && !p.core_substream && !p.core_asset);
    auto lower = data;
    lower[17] = 0x80; lower[258] = 0x43; lower[259] = 0xc4;
    CHECK(parse(lower).presentations[1].asset_masks[0] == 0x80); // ExSS 0 has its own IDs.
    auto local = data;
    local[18] = 0x80; local[258] = 0x2b; local[259] = 0x62;
    reject(local); // ExSS 1 only declares assets 0 and 1.
    const auto& a = f.assets[0];
    CHECK(a.channels == 8 && a.sample_rate == 88200 && a.channel_mask == 0x84b);
    CHECK(a.coding_mode == 0 && a.component_mask == 0xe1 && a.component_count == 3);
    CHECK(a.components[0].kind == Kind::xbr && a.components[1].kind == Kind::xxch);
    CHECK(a.components[2].kind == Kind::x96);
    for (unsigned i = 0; i < 3; ++i) {
        const auto& c = a.components[i];
        CHECK(c.byte_offset == 260 + 16 * i && c.byte_count == 16);
        CHECK(c.sync_present && c.header_bytes == 12);
        auto bad = data;
        bad[c.byte_offset + 11] ^= 1;
        reject(bad);
    }
    const auto& b = f.assets[1];
    CHECK(b.index == 1 && b.byte_offset == 308 && b.byte_count == 8);
    CHECK(!b.one_to_one && b.representation_type == 2);
    CHECK(b.coding_mode == 2 && b.component_mask == 0x100);
    CHECK(b.components[0].kind == Kind::lbr && b.components[0].sync_present);
    data[312] = 2; // LBR initialization header exceeds the asset.
    reject(data);
    data[312] = 1;
    data[62] = 0x70; data[258] = 0x31; data[259] = 0x8d;
    reject(data); // Duplicate asset index.
}

void omitted_static_fields() {
    const Data continuation{
        0x64, 0x58, 0x20, 0x25, 0x00, 0x02, 0xe0, 0x03, 0xe0, 0x00, 0x70, 0x30,
        0x02, 0x01, 0x00, 0x07, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x6b, 0xd0,
        0x41, 0xa2, 0x95, 0x47, 0x02, 0x00, 0x08, 0x50
    };
    const auto f = parse(continuation);
    CHECK(!f.static_fields && !f.reference_clock && !f.duration_samples);
    CHECK(f.asset_count == 1 && f.presentation_count == 1);
    const auto& a = f.assets[0];
    CHECK(a.component_mask == 0x201 && a.component_count == 1 && !a.channels);
    CHECK(a.components[0].kind == Kind::xll && !a.components[0].sync_present);
    CHECK(!a.xll.version && !a.xll.navi_bytes);

    Data core{
        0x64, 0x58, 0x20, 0x25, 0x00, 0x02, 0xe0, 0x0e, 0xe0, 0x05, 0xf0, 0x28,
        0x00, 0x10, 0x01, 0x7e, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0xe8,
        0x02, 0xb0, 0x92, 0x61
    };
    core.resize(120);
    const auto c = parse(core).assets[0].components[0];
    CHECK(c.kind == Kind::core && c.sync_present && c.byte_count == 96);
    core[24] = 0x7f; core[25] = 0xfe; core[26] = 0x80; core[27] = 0x01;
    reject(core); // The embedded core has its own synchronization word.
}
} // namespace

int main() try {
    xll_navigation();
    core_residual();
    descriptor_tail();
    higher_rate();
    invalid_sizes_and_protection();
    presentation_assets();
    multiple_assets();
    omitted_static_fields();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

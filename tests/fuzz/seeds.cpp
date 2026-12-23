// SPDX-License-Identifier: Apache-2.0
// Writes the seed corpus of every fuzz target from the repository's own
// samples and test fixtures, so nothing generated is checked in:
//
//   ooa_fuzz_seeds OUT_DIR SAMPLES_DIR [ADM_FIXTURE_DIR]
//
// OUT_DIR/<target>/ receives the seeds in each target's input layout (see the
// comment at the top of each *_fuzz.cpp). SAMPLES_DIR holds c_api_room.ec3 and
// c_api_mono.ac3; ADM_FIXTURE_DIR, when given, holds the files that
// `ooa_adm_reader_tests --write-fixtures` writes.
#include "../fixtures/iamf_mp4.hpp"
#include "../fixtures/iamf_stream.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

void save(const fs::path& directory, const std::string& name, const Bytes& bytes) {
    fs::create_directories(directory);
    std::ofstream out(directory / name, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!out)
        throw std::runtime_error("cannot write " + (directory / name).string());
}

Bytes read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Bytes prefixed(std::uint8_t first, const Bytes& rest) {
    Bytes out{first};
    out.insert(out.end(), rest.begin(), rest.end());
    return out;
}

// The record layout of fuzz_support.hpp: a 16-bit little-endian length, then
// the record, whose first byte carries the start bit, dropped bits and flags.
void record(Bytes& out, std::uint8_t flags, const Bytes& data) {
    const auto length = data.size() + 1;
    out.push_back(static_cast<std::uint8_t>(length));
    out.push_back(static_cast<std::uint8_t>(length >> 8));
    out.push_back(flags);
    out.insert(out.end(), data.begin(), data.end());
}

struct Bits {
    Bytes bytes;
    std::size_t count{};
    void put(std::uint64_t value, unsigned width) {
        for (unsigned bit = width; bit != 0; --bit, ++count) {
            if (count % 8 == 0)
                bytes.push_back(0);
            if ((value >> (bit - 1)) & 1)
                bytes.back() |= static_cast<std::uint8_t>(0x80U >> (count % 8));
        }
    }
    void pad(unsigned value = 0) { put(value ? 0xff : 0, static_cast<unsigned>((8 - count % 8) % 8)); }
    // ETSI TS 102 366 Annex H variable_bits.
    void variable(std::uint64_t value, unsigned width) {
        std::uint64_t range = std::uint64_t{1} << width;
        unsigned groups = 1;
        while (value >= range) {
            value -= range;
            ++groups;
            range <<= width;
        }
        for (unsigned group = groups; group != 0; --group) {
            put((value >> ((group - 1) * width)) & ((std::uint64_t{1} << width) - 1), width);
            put(group != 1, 1);
        }
    }
};

// One EMDF container (ETSI TS 102 366 Annex H) carrying the payloads, each
// with no optional configuration, and the primary protection code 1.
Bytes emdf(const std::vector<std::pair<unsigned, Bytes>>& payloads) {
    Bits body;
    body.put(0, 2); // emdf_version
    body.put(0, 3); // key_id
    for (const auto& [id, data] : payloads) {
        body.put(id, 5);
        body.put(0, 6); // No sample offset, duration, group or codec data; retain; not frame aligned.
        body.variable(data.size(), 8);
        for (const auto byte : data)
            body.put(byte, 8);
    }
    body.put(0, 5); // Terminator.
    body.put(1, 2); // 8-bit primary protection.
    body.put(0, 2);
    body.put(0xa9, 8);
    body.pad();
    Bits container;
    container.put(0x5838, 16);
    container.put(body.bytes.size(), 16);
    container.bytes.insert(container.bytes.end(), body.bytes.begin(), body.bytes.end());
    return container.bytes;
}

// OAMD packets without object elements (ETSI TS 103 420 section 4.3): a
// program assignment of `slots` objects, the dynamic-only form with or
// without LFE.
Bytes oamd_packet(unsigned slots, bool lfe) {
    Bits b;
    b.put(0, 2); // oa_md_version_bits
    const unsigned count = slots - 1;
    b.put(count < 31 ? count : 31, 5);
    if (count >= 31)
        b.put(count - 31, 7);
    b.put(1, 1); // Dynamic objects only.
    b.put(lfe, 1);
    b.put(0, 1); // No alternate element IDs.
    b.put(0, 4); // No elements.
    b.pad();
    return b.bytes;
}

// JOC frames whose objects carry no side information this frame (ETSI TS 103
// 420 section 5.2): the header, then one "not present" bit per object.
Bytes joc_frame(unsigned sequence, unsigned config, unsigned objects) {
    Bits b;
    b.put(config, 3);
    b.put(objects - 1, 6);
    b.put(0, 3); // No extension.
    b.put(4, 3);
    b.put(0, 5);
    b.put(sequence, 10);
    for (unsigned i = 0; i < objects; ++i)
        b.put(0, 1);
    b.pad(1);
    return b.bytes;
}

void access_unit_seeds(const fs::path& out, const fs::path& samples) {
    unsigned n = 0;
    for (const auto* name : {"c_api_room.ec3", "c_api_mono.ac3"}) {
        const auto bytes = read(samples / name);
        for (const int chunk : {0, 6, 96})
            save(out / "access_unit", "seed-" + std::to_string(n++),
                 prefixed(static_cast<std::uint8_t>(chunk), bytes));
    }
}

void emdf_oamd_joc_seeds(const fs::path& out) {
    const auto oamd4 = oamd_packet(4, true);
    const auto oamd32 = oamd_packet(32, false);
    const auto joc = joc_frame(1, 0, 2);

    Bytes chain;
    record(chain, 0, emdf({}));
    record(chain, 0, emdf({{11, oamd4}, {14, joc}}));
    save(out / "emdf", "seed-0", chain);
    Bytes unaligned;
    Bytes shifted{0};
    for (const auto byte : emdf({{11, oamd32}}))
        shifted.back() |= byte >> 3, shifted.push_back(static_cast<std::uint8_t>(byte << 5));
    record(unaligned, 3 | 5 << 3, shifted); // Start bit 3, the last 5 bits dropped.
    save(out / "emdf", "seed-1", unaligned);

    Bytes oamd;
    record(oamd, 0, oamd4);
    record(oamd, 0, oamd32);
    record(oamd, 0x40, oamd_packet(17, true)); // After a reset.
    save(out / "oamd", "seed-0", oamd);

    Bytes frames;
    for (unsigned sequence = 0; sequence < 4; ++sequence)
        record(frames, 0, joc_frame(sequence, 0, 2));
    save(out / "joc", "seed-0", frames);
    Bytes configs;
    record(configs, 0, joc_frame(5, 1, 16));
    record(configs, 0x40, joc_frame(9, 0, 16));
    save(out / "joc", "seed-1", configs);
}

void iamf_seeds(const fs::path& out) {
    using namespace iamf_mp4_fixture;
    const std::vector<Sequence> sequences{presentations(), bed_alone(), mono_tones(4, 480)};
    unsigned n = 0;
    for (const auto& sequence : sequences) {
        const auto raw = sequence.raw();
        // Empty, partial and full prefix reads.
        for (const auto cut : {0, 37, 255})
            save(out / "iamf_obu", "seed-" + std::to_string(n++), prefixed(static_cast<std::uint8_t>(cut), raw));
    }

    std::vector<Options> options(6);
    options[1].fragmented = true;
    options[1].fragments = 2;
    options[2].roll = -1;
    options[2].edits = {{960, 80}};
    options[3].second_entry = true;
    options[3].co64 = true;
    options[3].samples_per_chunk = 2;
    options[4].then = {bed_alone(2)};
    options[5].stz2 = 16;
    options[5].leading_track = true;
    n = 0;
    for (const auto& option : options)
        save(out / "iamf_mp4", "seed-" + std::to_string(n++), prefixed(0, iamf_mp4_fixture::write(presentations(), option)));
}

// ISO BMFF boxes for the TrueHD segment feed. The AUs are placeholders with a
// valid length field. Every fourth starts with a 48 kHz major sync.
Bytes be(std::uint64_t value, unsigned bytes) {
    Bytes out;
    for (unsigned i = bytes; i != 0; --i)
        out.push_back(static_cast<std::uint8_t>(value >> (8 * (i - 1))));
    return out;
}

Bytes operator+(Bytes left, const Bytes& right) {
    left.insert(left.end(), right.begin(), right.end());
    return left;
}

Bytes box(const char (&type)[5], std::initializer_list<Bytes> parts) {
    Bytes body;
    for (const auto& part : parts)
        body.insert(body.end(), part.begin(), part.end());
    Bytes out = be(8 + body.size(), 4);
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Bytes truehd_init() {
    const Bytes zero4 = be(0, 4);
    const auto mlpa = box("mlpa", {Bytes(6), be(1, 2), Bytes(8), be(2, 2), be(16, 2), zero4, be(48000, 4),
                                   box("dmlp", {zero4, be(0, 2), zero4})});
    const auto table = box("stbl", {box("stsd", {zero4, be(1, 4), mlpa}), box("stts", {zero4, zero4}),
                                    box("stsc", {zero4, zero4}), box("stsz", {zero4, zero4, zero4}),
                                    box("stco", {zero4, zero4})});
    const auto info = box("minf", {box("smhd", {zero4, zero4}),
                                   box("dinf", {box("dref", {zero4, be(1, 4), box("url ", {be(1, 4)})})}), table});
    const auto media = box("mdia", {box("mdhd", {zero4, Bytes(8), be(48000, 4), zero4, zero4}),
                                    box("hdlr", {zero4, zero4, {'s', 'o', 'u', 'n'}, Bytes(13)}), info});
    const auto track = box("trak", {box("tkhd", {be(3, 4), Bytes(8), be(1, 4), Bytes(68)}), media});
    return box("ftyp", {{'i', 's', 'o', '6'}, zero4}) +
           box("moov", {box("mvhd", {zero4, Bytes(8), be(48000, 4), Bytes(84)}),
                        box("mvex", {box("trex", {zero4, be(1, 4), be(1, 4), be(40, 4), zero4, zero4})}), track});
}

Bytes truehd_segment(std::uint32_t sequence, std::uint64_t first_au, unsigned count) {
    Bytes media, sizes;
    for (unsigned i = 0; i < count; ++i) {
        const bool major = (first_au + i) % 4 == 0;
        Bytes au(major ? 16 : 8);
        au[1] = static_cast<std::uint8_t>(au.size() / 2);
        if (major) {
            const Bytes sync = be(0xf8726fba, 4);
            std::copy(sync.begin(), sync.end(), au.begin() + 4);
        }
        media.insert(media.end(), au.begin(), au.end());
        const auto size = be(au.size(), 4);
        sizes.insert(sizes.end(), size.begin(), size.end());
    }
    const auto moof = [&](std::uint32_t offset) {
        return box("moof", {box("mfhd", {be(0, 4), be(sequence, 4)}),
                            box("traf", {box("tfhd", {be(0x020008, 4), be(1, 4), be(40, 4)}),
                                         box("tfdt", {be(1u << 24, 4), be(40 * first_au, 8)}),
                                         box("trun", {be(0x201, 4), be(count, 4), be(offset, 4), sizes})})});
    };
    const auto size = static_cast<std::uint32_t>(moof(0).size() + 8);
    return box("styp", {{'m', 's', 'd', 'h'}, be(0, 4)}) + moof(size) + box("mdat", {media});
}

void truehd_segment_seeds(const fs::path& out) {
    // Deliver segments 1, 0 and 2 to their tickets, a duplicate, then drain.
    const std::vector<std::pair<std::uint8_t, Bytes>> calls{
        {0x08, truehd_segment(2, 8, 8)}, {0x00, truehd_segment(1, 0, 8)}, {0x04 | 0x08, truehd_segment(1, 0, 8)},
        {0x07, {}}, {0x00, truehd_segment(3, 16, 4)}, {0x0e, {}}, {0x02, {}}, {0x00, truehd_segment(1, 0, 4)},
        {0x07, {}}};
    Bytes input;
    const auto init = truehd_init();
    input.push_back(static_cast<std::uint8_t>(init.size()));
    input.push_back(static_cast<std::uint8_t>(init.size() >> 8));
    input.insert(input.end(), init.begin(), init.end());
    for (const auto& [op, body] : calls) {
        Bytes data{op};
        data.insert(data.end(), body.begin(), body.end());
        input.push_back(static_cast<std::uint8_t>(data.size()));
        input.push_back(static_cast<std::uint8_t>(data.size() >> 8));
        input.insert(input.end(), data.begin(), data.end());
    }
    save(out / "truehd_segments", "seed-0", input);
    save(out / "truehd_segments", "seed-init", Bytes(input.begin(), input.begin() + 2 + init.size()));
}

// The chunk payloads of a RIFF, RF64 or BW64 file, by four-character code.
std::vector<std::pair<std::string, Bytes>> chunks(const Bytes& file) {
    auto le = [&](std::size_t at, unsigned bytes) {
        std::uint64_t value = 0;
        for (unsigned i = 0; i < bytes && at + i < file.size(); ++i)
            value |= std::uint64_t(file[at + i]) << (8 * i);
        return value;
    };
    std::vector<std::pair<std::string, Bytes>> out;
    std::uint64_t ds64_data = 0;
    for (std::size_t at = 12; at + 8 <= file.size();) {
        const std::string id(file.begin() + static_cast<std::ptrdiff_t>(at),
                             file.begin() + static_cast<std::ptrdiff_t>(at + 4));
        std::uint64_t size = le(at + 4, 4);
        if (id == "ds64")
            ds64_data = le(at + 16, 8); // riffSize, then dataSize.
        else if (id == "data" && size == 0xffffffffU)
            size = ds64_data;
        const auto body = at + 8;
        const auto end = static_cast<std::size_t>(std::min<std::uint64_t>(file.size(), body + size));
        out.emplace_back(id, Bytes(file.begin() + static_cast<std::ptrdiff_t>(body),
                                   file.begin() + static_cast<std::ptrdiff_t>(end)));
        at = end + (size % 2);
    }
    return out;
}

void adm_seeds(const fs::path& out, const fs::path& fixtures) {
    unsigned n = 0;
    for (const auto& entry : fs::directory_iterator(fixtures)) {
        if (entry.path().extension() != ".wav")
            continue;
        auto file = read(entry.path());
        Bytes chna, axml;
        for (auto& [id, body] : chunks(file)) {
            if (id == "chna")
                chna = std::move(body);
            else if (id == "axml")
                axml = std::move(body);
        }
        file.push_back(2); // Two frames a read.
        save(out / "adm_bw64", "seed-" + std::to_string(n), file);
        if (chna.empty())
            continue;
        Bytes input;
        for (int i = 0; i < 4; ++i)
            input.push_back(static_cast<std::uint8_t>(chna.size() >> (8 * i)));
        input.insert(input.end(), chna.begin(), chna.end());
        input.insert(input.end(), axml.begin(), axml.end());
        save(out / "adm_axml", "seed-" + std::to_string(n), input);
        ++n;
    }
}

} // namespace

int main(int argc, char** argv) try {
    if (argc != 3 && argc != 4) {
        std::cerr << "usage: ooa_fuzz_seeds OUT_DIR SAMPLES_DIR [ADM_FIXTURE_DIR]\n";
        return 2;
    }
    const fs::path out(argv[1]);
    access_unit_seeds(out, argv[2]);
    emdf_oamd_joc_seeds(out);
    iamf_seeds(out);
    truehd_segment_seeds(out);
    if (argc == 4)
        adm_seeds(out, argv[3]);
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

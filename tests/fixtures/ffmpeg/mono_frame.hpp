#pragma once

#include <array>
#include <span>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace eac3_fixture {

struct Field {
    int offset;
    int count;
    unsigned value;
};

inline void write(std::vector<uint8_t>& bytes, int offset, int width, unsigned value) {
    for (int i = 0; i < width; ++i) {
        const int pos = offset + i;
        const uint8_t mask = 0x80u >> (pos % 8);
        auto& byte = bytes.at(pos / 8);
        if ((value >> (width - 1 - i)) & 1) byte |= mask;
        else byte &= static_cast<uint8_t>(~mask);
    }
}

inline void update_crc(std::vector<uint8_t>& bytes) {
    uint16_t crc = 0;
    for (std::size_t i = 2; i < bytes.size() - 2; ++i) {
        crc ^= static_cast<uint16_t>(bytes[i] << 8);
        for (int bit = 0; bit < 8; ++bit)
            crc = static_cast<uint16_t>((crc << 1) ^ ((crc & 0x8000) ? 0x8005 : 0));
    }
    bytes[bytes.size() - 2] = static_cast<uint8_t>(crc >> 8);
    bytes.back() = static_cast<uint8_t>(crc);
}

struct Frame {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(96);
    std::vector<Field> skips;
    Field aux{};
    int audio_end{};
    int addbsil_offset{};
    int gaq_group_offset{};
};

enum class AhtMode { gaq, vq };

// TS 102 366 E.1.2. Mono, 48 kHz, D45 with zero differential exponents.
// Short frames use minimum SNR. Six-block frames carry a type-A extension
// and use AHT with one gain triplet or a sequence of six-value VQ indices.
inline Frame mono_frame(int blocks, bool skip_fields, bool aux, bool dependent = false,
                        AhtMode mode = AhtMode::gaq) {
    const bool aht = blocks == 6;
    if (!aht && (blocks < 1 || blocks > 3)) throw std::invalid_argument("block count");
    Frame frame;
    if (aht) frame.bytes.resize(768);
    int pos = 0;
    const auto put = [&](int width, unsigned value) {
        write(frame.bytes, pos, width, value);
        pos += width;
    };
    put(16, 0x0b77);
    put(2, dependent ? 1 : 0);
    put(3, 0);                      // substreamid
    put(11, frame.bytes.size() / 2 - 1);
    put(2, 0);                      // fscod
    put(2, aht ? 3 : blocks - 1);             // numblkscod
    put(3, 1);                      // acmod: mono
    put(1, 0);                      // lfeon
    put(5, 16);                     // bsid
    put(5, 31);                     // dialnorm
    put(1, 0);                      // compre
    if (dependent) {
        put(1, 1);                  // chanmape
        put(16, 0x4000);            // center
    }
    put(2, 0);                      // mixmdate, infomdate
    if (!dependent && !aht) put(1, 1); // convsync
    put(1, aht);                    // addbsie
    if (aht) {
        frame.addbsil_offset = pos;
        put(6, 1);                  // two additional bytes
        put(8, 1);                  // ec3_extension_type_a
        put(8, 1);                  // complexity_index_type_a
        put(2, 3);                  // expstre, ahte
    }
    put(8, 0);                      // snroffststr through dbaflde
    put(1, skip_fields);            // skipflde
    put(1, 0);                      // spxattene
    put(2, 3);                      // D45 in block zero
    for (int i = 1; i < blocks; ++i) put(2, 0); // exponent reuse
    if (!dependent) put(aht ? 5 : 1, 0); // converter exponent strategy
    if (aht) put(1, 1);             // chahtinu
    put(10, !aht ? 0 : mode == AhtMode::gaq ? 495 : 165); // csnroffst, fsnroffst
    if (blocks > 1) put(1, 0);      // blkstrtinfoe
    for (int block = 0; block < blocks; ++block) {
        put(2, 0);                  // dynrnge and SPX use/strategy
        if (block == 0) {
            put(6, 0);              // chbwcod: 73 bins
            put(4, 12);             // initial exponent
            for (int group = 0; group < 6; ++group) put(7, 62);
            put(2, 0);              // gainrng
        }
        if (!dependent) put(1, 0);  // convsnroffste
        if (skip_fields) {
            put(1, 1);              // skiple
            put(9, 2);              // skipl in bytes
            const unsigned value = 0x3460 + block;
            frame.skips.push_back({pos, 16, value});
            put(16, value);
        }
        if (aht && block == 0 && mode == AhtMode::vq) {
            // SNR 165 and exponent 12 select HEBAP 1, 5, 3 and 1 in
            // bins [0,2), [2,28), [28,49) and [49,73), respectively.
            put(2, 0);
            put(2, 2); // First index is 2, remaining indices are zero.
            pos += 2 + 26 * 7 + 21 * 4 + 24 * 2;
        } else if (aht && block == 0) {
            put(2, 3);              // chgaqmod, three gains per codeword
            frame.gaq_group_offset = pos;
            put(5, 26);             // mapped gains (2, 2, 2)
            // SNR 495 and exponent 12 assign hebap 16 to bins 0,1 and
            // hebap 17 to bins 2..72. All six mantissas per bin are zero.
            pos += 6 * (2 * (11 - 2) + 71 * 12);
        }
    }
    frame.audio_end = pos;
    if (aux) {
        constexpr int aux_count = 13;
        pos = static_cast<int>(frame.bytes.size()) * 8 - 32 - aux_count;
        frame.aux = {pos, aux_count, 0x1593};
        put(aux_count, frame.aux.value);
        put(14, aux_count);
        put(1, 1);                  // auxdatae
    }
    update_crc(frame.bytes);
    return frame;
}

// Default OAMD with two dynamic slots and a cfg0 two-row JOC parameter set in EMDF group two.
inline constexpr std::array<std::uint8_t, 42> two_slot_emdf{
        0x58,0x38,0x00,0x26,0x1a,0xcc,0x80,0x20,0x00,0xf0,0x18,0x23,0x60,0x00,
        0x28,0xe9,0x02,0xc0,0x20,0x4a,0x52,0x16,0x01,0x00,0x03,0x8c,0x80,0x20,
        0x00,0x90,0x04,0x40,0x00,0x10,0x10,0x15,0xc0,0x54,0x00,0x14,0x00,0x00};

inline void put_auxiliary_data(std::vector<uint8_t>& frame, std::span<const uint8_t> container) {
    const int footer = static_cast<int>(frame.size()) * 8 - 32;
    for (std::size_t i = 0; i < container.size(); ++i)
        write(frame, footer - 8 * static_cast<int>(container.size() - i), 8, container[i]);
    write(frame, footer, 14, container.size() * 8);
    write(frame, footer + 14, 1, 1);
    update_crc(frame);
}

inline std::vector<uint8_t> mono_with_joc_oamd() {
    auto bytes = mono_frame(6, false, false).bytes;
    put_auxiliary_data(bytes, two_slot_emdf);
    return bytes;
}

// Authored 32 kbit/s mono AC-3 with six dither-only blocks, a 16-bit skip
// field in block 2 and 13 auxiliary bits. Both CRC partitions are encoded.
inline std::vector<uint8_t> ac3_mono() {
    std::vector<uint8_t> bytes{
        0x0b,0x77,0x66,0x20,0x00,0x40,0x2f,0x80,0x2b,0x01,0x9f,0x3e,0x7c,0xf9,
        0xf3,0xe2,0x00,0x20,0x00,0x10,0x04,0x04,0x04,0x24,0x68,0x80,0x20,0x08};
    bytes.resize(122);
    bytes.insert(bytes.end(), {0x15,0x93,0x00,0x36,0x0f,0xce});
    return bytes;
}

// Distinguish transport periods without changing the AC-3 header. Only
// the auxiliary field and its second-partition CRC vary between frames.
inline std::vector<std::vector<uint8_t>> numbered_ac3_mono(unsigned count) {
    std::vector<std::vector<uint8_t>> frames(count, ac3_mono());
    for (unsigned i = 0; i < count; ++i) {
        auto& bytes = frames[i];
        write(bytes, static_cast<int>(bytes.size()) * 8 - 32 - 13, 13, i);
        update_crc(bytes);
    }
    return frames;
}

} // namespace eac3_fixture

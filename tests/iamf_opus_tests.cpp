// SPDX-License-Identifier: Apache-2.0
// Opus in IAMF (sections 3.11.1, 3.2, 3.5) with streams encoded here by the
// pinned libopus in every coding mode (tests/fixtures/iamf_opus.hpp).
//
// - Pre-skip and end trims: IamfReader's valid samples are, bit for bit,
//   libopus decoding the same packets and dropping the pre-skip and the end
//   trim; leading frames trimmed whole deliver nothing; CELT output lines up
//   with the source.
// - Seeking: decoding from audio_roll_distance frames before the target frame
//   (iamf_mp4_preroll_start) and discarding the samples before the target is,
//   bit for bit, a fresh libopus decoder fed the same packets from the same
//   frame. Against decoding from the start, a pre-roll that reaches the first
//   frame gives the same samples. Otherwise, for CELT, the pre-roll at least
//   halves the error energy of the first 200 ms after the target, which then
//   passes the Opus conformance comparison (opus_compare quality >= 0). SILK
//   carries its long-term prediction across frames: there the difference to
//   decoding from the start is reported, as the pre-roll of 80 ms does not
//   bound it (RFC 7845 section 4.6 recommends at least that much).
// - The MP4 track decodes as the raw sequence.
#include "fixtures/iamf_opus.hpp"
#include "fixtures/opus_compare.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace ooa;
using namespace iamf_opus_fixture;
using iamf_fixture::Bytes;
namespace mp4 = iamf_mp4_fixture;

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + ": " #expr);                        \
    } while (false)

namespace {

void trims_match_libopus() {
    std::cout << "stream | pre-skip | frames | leading frames trimmed whole | end trim | SNR to source at lags -24 -1 0 1 24 (dB)\n";
    for (const auto& s : streams()) {
        const auto e = encode(s, rate / 2);
        for (const auto& packet : e.packets) CHECK(packet_mode(packet) == s.mode);
        const auto frames = decode(e.sequence.raw());
        CHECK(frames.size() == e.frames());
        std::size_t whole = 0;
        for (std::size_t f = 0; f < frames.size(); ++f) {
            const auto& info = frames[f].info;
            CHECK(info.sample_count == s.frame && info.start_sample == static_cast<std::int64_t>(f * s.frame));
            CHECK(frames[f].elements.at(0).planes.size() == s.channels);
            CHECK(info.codec_valid.begin.value_or(0) == e.trim_start(f));
            CHECK(info.codec_valid.end.value_or(s.frame) == s.frame - e.trim_end_of(f));
            if (e.trim_start(f) == s.frame) ++whole;
        }
        CHECK(whole == e.pre_skip / s.frame);
        // Each frame names the first byte of its own unit (its temporal delimiter), also after units trimmed whole.
        std::uint64_t at = e.sequence.descriptors.size();
        for (std::size_t f = 0; f < frames.size(); ++f) {
            CHECK(frames[f].source_byte_offset == at);
            at += 2 + e.sequence.units[f].size();
        }
        const auto decoded = valid(frames);
        CHECK(decoded.size() == e.source.size());
        CHECK(decoded == libopus(e));
        auto snr_at = [&](int lag) {
            const std::size_t c = s.channels, n = decoded.size() / c;
            double err = 0, sig = 0;
            for (std::size_t i = 4800; i + 4800 < n; ++i)
                for (std::size_t k = 0; k < c; ++k) {
                    const double x = e.source[c * (i + lag) + k], y = decoded[c * i + k];
                    err += (x - y) * (x - y);
                    sig += x * x;
                }
            return 10 * std::log10(sig / err);
        };
        std::cout << s.label << " | " << e.pre_skip << " | " << e.frames() << " | " << whole << " | " << e.trim_end << " |";
        for (int lag : {-24, -1, 0, 1, 24}) std::cout << ' ' << std::fixed << std::setprecision(1) << snr_at(lag);
        std::cout << '\n';
        // CELT keeps the waveform: the error to the source is smallest at lag 0.
        if (s.mode == Mode::celt)
            for (int lag : {-24, -1, 1, 24}) CHECK(snr_at(lag) < snr_at(0));
    }
}

void seeking_matches_libopus_and_converges() {
    std::cout << "stream | roll | seek to | first decoded frame | SNR of the target frame and the next three to "
                 "decoding from the start (dB) | quality over 200 ms | frames until identical | same without pre-roll\n";
    std::uint32_t lcg = 12345;
    for (const auto& s : streams()) {
        const auto e = encode(s, 2 * rate);
        const auto continuous = valid(decode(e.sequence.raw()));
        const std::size_t c = s.channels, total = continuous.size() / c, reach = std::size_t(-e.roll);
        // The first samples, the first frame whose pre-roll stops short of the
        // stream start, three random positions and the last sample.
        std::vector<std::size_t> positions{0, 1, (reach + 1) * s.frame - e.pre_skip + 5};
        for (int i = 0; i < 3; ++i) {
            lcg = lcg * 1664525u + 1013904223u;
            positions.push_back(4800 + lcg % (total - 14400));
        }
        positions.push_back(total - 1);
        for (const auto p : positions) {
            const std::vector<float> expected(continuous.begin() + static_cast<std::ptrdiff_t>(c * p), continuous.end());
            const std::size_t span = std::min<std::size_t>(expected.size(), c * 9600);
            double error[2]{};
            std::cout << s.label << " | " << e.roll << " | " << p;
            for (const bool preroll : {true, false}) {
                std::vector<std::size_t> starts;
                std::size_t first = 0;
                const auto out = seek(e, p, preroll, first, &starts);
                CHECK(out.size() == expected.size());
                CHECK(out == libopus(e, first, p));
                std::size_t identical = starts.size();
                for (std::size_t f = starts.size(); f-- > 0;) {
                    const auto to = f + 1 < starts.size() ? starts[f + 1] : out.size();
                    if (!std::equal(out.begin() + starts[f], out.begin() + to, expected.begin() + starts[f])) break;
                    identical = f;
                }
                error[preroll ? 0 : 1] = error_energy(expected, out, 0, span);
                const bool quality = identical > 0 && span >= c * opus_compare::window_size;
                const double q = quality ? opus_compare::quality(expected, out, span, int(c)) : 100.0;
                std::cout << " | " << first << " |";
                for (std::size_t f = 0; f < std::min<std::size_t>(starts.size(), 4); ++f) {
                    const auto to = f + 1 < starts.size() ? starts[f + 1] : out.size();
                    std::cout << ' ' << std::fixed << std::setprecision(1) << snr_db(expected, out, starts[f], to);
                }
                std::cout << " | " << q << " | " << identical;
                if (!preroll) continue;
                if (first == 0) CHECK(out == expected);
                if (s.mode == Mode::celt && quality) CHECK(q >= 0);
            }
            std::cout << '\n';
            if (s.mode == Mode::celt && error[0] > 0) CHECK(error[0] <= error[1] / 2);
        }
    }
}

void mp4_track_decodes_as_the_raw_sequence() {
    const auto e = encode(streams().front(), rate / 2);
    for (const bool fragmented : {false, true}) {
        const auto file = mp4::write(e.sequence, {.fragmented = fragmented, .roll = e.roll});
        const auto parsed = read_iamf_mp4(file.size(), [&](std::uint64_t at, std::span<std::uint8_t> out) {
            if (at > file.size() || out.size() > file.size() - at) return false;
            std::memcpy(out.data(), file.data() + at, out.size());
            return true;
        });
        CHECK(parsed.status == IamfMp4Status::ok && parsed.tracks.front().roll_distance == e.roll);
        Bytes sequence = parsed.tracks.front().descriptors;
        for (const auto& s : parsed.tracks.front().samples)
            sequence.insert(sequence.end(), file.begin() + static_cast<std::ptrdiff_t>(s.offset),
                            file.begin() + static_cast<std::ptrdiff_t>(s.offset + s.size));
        CHECK(valid(decode(sequence)) == valid(decode(e.sequence.raw())));
    }
}

} // namespace

int main() {
    try {
        CHECK((iamf_decoded_codecs() == std::vector<std::string>{"ipcm", "Opus"}));
        trims_match_libopus();
        seeking_matches_libopus_and_converges();
        mp4_track_decodes_as_the_raw_sequence();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

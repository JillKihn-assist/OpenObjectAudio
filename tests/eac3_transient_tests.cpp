// SPDX-License-Identifier: Apache-2.0
#include "eac3_transient.hpp"
#include "fixtures/ffmpeg/decoder_test.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <stdexcept>
#include <vector>

namespace {
using ooa::eac3::Transient;
using ooa::eac3::TransientInfo;
using Signal = std::array<float, 4608>;

Signal signal() {
    Signal result;
    for (unsigned i = 0; i < result.size(); ++i)
        result[i] = static_cast<float>(.6 * std::sin(i * .061) + .3 * std::sin(i * .104));
    return result;
}

// Offline synthesis from a separate, contiguous copy of the original PCM.
// Use absolute sample positions and sine-squared weights for both fades.
void correct(Signal& data, unsigned transient, unsigned length) {
    const auto original = data;
    const auto previous = (transient / 256 - 1) * 256;
    const auto pn = transient - previous;
    const auto source = previous - 512 - pn;
    const auto start = previous - 256 - length;
    for (auto i = start; i < transient; ++i) {
        const double phase = std::min({1., (i - start) / 255., (transient - 1 - i) / 127.});
        const double amplitude = std::sin(.5 * std::numbers::pi * phase);
        const double w = amplitude * amplitude;
        data[i] = static_cast<float>(original[i] * (1 - w) + original[source + i - start] * w);
    }
}

struct Stream {
    Transient decoder;
    Signal pcm = signal();
    unsigned offset{};

    void send(unsigned size, std::optional<TransientInfo> info = {}) {
        if (!decoder.process(std::span{pcm}.subspan(offset, size), info))
            throw std::runtime_error("unexpectedly rejected transient");
        offset += size;
    }

    void reject(TransientInfo info) {
        const auto before = pcm;
        if (decoder.process(std::span{pcm}.subspan(offset, 1536), info) || before != pcm)
            throw std::runtime_error("unavailable transient history or overlap accepted");
    }

    void compare(const Signal& expected) const {
        for (unsigned i = 0; i < offset; ++i)
            if (!(std::abs(pcm[i] - expected[i]) <= 2e-7))
                throw std::runtime_error("transient synthesis differs from offline reference");
    }
};

// The final syncframe in AU 0 can announce a correction that reaches AU 3.
// The control carries the same mantissas without an announcement.
eac3_test::Bytes access_unit(unsigned au, bool announce) {
    using namespace eac3_fixture;
    eac3_test::Bytes bytes;
    for (unsigned block = 0; block < 6; ++block) {
        auto frame = channel_frame(1, false, 1024 + 512 * (6 * au + block));
        // One independent mono block, no optional BSI. The frame SNR follows
        // ten syntax flags, D45 and one converter exponent flag (§E.1.2.3).
        constexpr int audfrm = 55;
        write(frame, audfrm - 2, 1, block == 0); // convsync
        if (announce && block == 5) {
            constexpr int after_snr = audfrm + 10 + 2 + 1 + 10;
            constexpr int field = 1 + 10 + 8;
            constexpr int footer = 18; // auxdatae, crcrsv and crc2
            for (int i = static_cast<int>(frame.size() * 8) - footer - field; i-- > after_snr;)
                write(frame, i + field, 1, (frame[static_cast<unsigned>(i) / 8] >> (7 - i % 8)) & 1);
            write(frame, audfrm + 2, 1, 1); // transproce
            write(frame, after_snr, 1, 1); // chintransproc
            write(frame, after_snr + 1, 10, 1023);
            write(frame, after_snr + 11, 8, 240);
        }
        update_crc(frame);
        bytes.insert(bytes.end(), frame.begin(), frame.end());
    }
    return bytes;
}

void seek_preroll() {
    using eac3_test::decode_au;
    using eac3_test::require;
    const std::array stream{access_unit(0, true), access_unit(1, false),
                            access_unit(2, false), access_unit(3, false)};
    eac3_test::Decoder decoder;
    const auto replay = [&](unsigned first) {
        for (auto i = first; i < 3; ++i) decode_au(decoder, stream[i], i);
        const auto target = decode_au(decoder, stream[3], 3);
        std::vector<float> pcm;
        for (const auto& frame : target.frames) {
            const auto& samples = frame.scene->data().planes.at(0).samples;
            pcm.insert(pcm.end(), samples.begin(), samples.end());
        }
        require(pcm.size() == 1536, "complete target AU");
        return pcm;
    };

    const auto continuous = replay(0);
    decoder.reset(1, 0);
    decode_au(decoder, access_unit(0, false));
    const auto control = replay(1);
    // The event ends at 5*256 + 4*1023 + 256 = 5628, sample 1020
    // of AU 3. Its correction starts at sample 16 with a lag of 524.
    require(continuous != control &&
            std::equal(continuous.begin(), continuous.begin() + 16, control.begin()) &&
            std::equal(continuous.begin() + 524, continuous.begin() + 892, control.begin()) &&
            std::equal(continuous.begin() + 1020, continuous.end(), control.begin() + 1020),
            "the announcement in AU 0 corrects the expected samples of AU 3");

    decoder.reset(2, 0);
    decode_au(decoder, stream[0]); // Queue the correction, then seek before it runs.
    decoder.reset(3, 0);
    require(replay(1) == control, "two pre-roll AUs omit the event and reset clears pending work");
    decoder.reset(4, 0);
    require(replay(0) == continuous, "replaying the announcement restores continuous PCM");
}
} // namespace

int main() {
    seek_preroll();

    // Maximum lag uses 764 existing samples. The first two rejected events
    // would modify an earlier frame or require PCM before the stream origin.
    Stream history;
    history.send(512);
    history.reject({64, 12});
    history.reject({127, 0});
    history.send(256);
    history.send(768, TransientInfo{127, 0});
    auto expected = signal();
    correct(expected, 768 + 764, 0);
    history.compare(expected);
    history.reject({127, 0});

    // Carry a partially completed fade and reject a second event whose
    // synthesis source intersects the first correction.
    Stream crossing;
    crossing.send(1536, TransientInfo{410, 232});
    crossing.reject({256, 0});
    crossing.send(256);
    crossing.send(512);
    expected = signal();
    correct(expected, 1896, 232);
    crossing.compare(expected);

    // Short syncframes can announce several disjoint future transients.
    // At length 255 the copied signal and the destination overlap maximally.
    Stream queued;
    expected = signal();
    for (unsigned i = 0; i < 4; ++i) {
        queued.send(256, TransientInfo{192 + 192 * i, 255});
        correct(expected, 1024 * (i + 1), 255);
    }
    queued.send(1536);
    queued.send(1536);
    queued.compare(expected);
}

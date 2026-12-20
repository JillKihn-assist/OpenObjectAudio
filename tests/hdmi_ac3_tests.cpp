// SPDX-License-Identifier: Apache-2.0
// Exercise the callback with the real C transport queue and host-owned
// buffers. No HAL calls, including device/format queries.
#include "../src/platform/hdmi_ac3.hpp"
#include "fixtures/ffmpeg/mono_frame.hpp"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa::hdmi;
using State = CoreAudioAc3::State;
using Bytes = std::vector<std::uint8_t>;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

struct Source {
    ooa_transport_api_v1 api{};
    ooa_transport* queue{};
    Bytes wire;

    Source() {
        CHECK(ooa_transport_get_api(1, 1, sizeof(api), &api) == OOA_TRANSPORT_OK);
        CHECK(api.create(OOA_TRANSPORT_AC3, &queue) == OOA_TRANSPORT_OK);
        CHECK(api.prepare_output(queue, 4) == OOA_TRANSPORT_OK);
    }
    ~Source() { api.destroy(queue); }

    void push(const Bytes& unit) {
        ooa_transport_result result{};
        CHECK(api.push(queue, unit.data(), static_cast<std::uint32_t>(unit.size()), &result) == OOA_TRANSPORT_OK);
        CHECK(result.burst_count == 1);
        const auto& burst = result.bursts[0];
        wire.insert(wire.end(), burst.bytes, burst.bytes + burst.byte_count);
    }

    void finish() {
        ooa_transport_result result{};
        CHECK(api.finish(queue, &result) == OOA_TRANSPORT_OK);
    }
};

void selection() {
    Source empty;
    CHECK(!Ac3Delivery{}.prime(empty.queue));
    empty.push(eac3_fixture::mono_frame(6, false, false).bytes);
    CHECK(!Ac3Delivery{}.prime(empty.queue)); // Same transport type, different IEC data type.

    for (const auto hz : {32000u, 44100u, 48000u}) {
        Source source;
        auto unit = eac3_fixture::ac3_mono();
        if (hz != 48000) {
            unit[4] = hz == 32000 ? 0x80 : 0x40;
            unit.resize(hz == 32000 ? 192 : 138);
        }
        source.push(unit);
        source.push(unit);
        Ac3Delivery out;
        CHECK(out.prime(source.queue));
        CHECK(!Ac3Delivery{}.prime(source.queue)); // Already read the first period.
        const auto rate = static_cast<double>(hz);
        const StreamFormat ac3{fourcc("cac3"), 0x4c, rate, rate, rate, 2, 16, 4, 1536, 6144};
        CHECK(out.accepts(rate, ac3, ac3));
        CHECK(!out.accepts(rate * 2, ac3, ac3));
        auto range = ac3;
        range.rate = 0;
        CHECK(!out.accepts(rate, range, range)); // Available, not current.
        auto pcm = ac3;
        pcm.id = fourcc("lpcm");
        CHECK(!out.accepts(rate, ac3, pcm) && !out.accepts(rate, pcm, ac3));
    }
}

void callbacks(std::initializer_list<unsigned> sizes) {
    Source source;
    auto unit = eac3_fixture::ac3_mono();
    for (unsigned i = 0; i < 4; ++i) {
        unit[5] = static_cast<std::uint8_t>(0x40 + i);
        source.push(unit);
    }
    source.finish();
    Ac3Delivery out;
    CHECK(out.prime(source.queue));
    CHECK(out.status().submitted_frames == 0);
    constexpr double origin = 8192.25;
    std::size_t sent{};
    double time = origin;
    auto size = sizes.begin();
    while (out.status().state == State::running) {
        const unsigned frames = *size;
        if (++size == sizes.end()) size = sizes.begin();
        Bytes buffer(4 * frames, 0xcc);
        const double now = time - 1024;
        out.render(buffer.data(), frames * 4, now, time);
        const auto count = std::min(buffer.size(), source.wire.size() - sent);
        CHECK(std::memcmp(buffer.data(), source.wire.data() + sent, count) == 0);
        CHECK(std::all_of(buffer.data() + count, buffer.data() + buffer.size(), [](auto b) { return b == 0xcc; }));
        sent += count;
        const auto report = out.status();
        CHECK(report.carrier_rate_hz == 48000 && report.submitted_frames == sent / 4);
        CHECK(report.first_output_sample == origin);
        CHECK(report.state == (now >= origin + 4 * 1536 ? State::drained : State::running));
        time += frames;
    }
    CHECK(sent == source.wire.size());
    out.stop();
    CHECK(out.status().state == State::drained);
}

void interruptions() {
    Source source;
    auto frame = eac3_fixture::ac3_mono();
    source.push(frame);
    Ac3Delivery old;
    CHECK(old.prime(source.queue));
    Bytes b(257 * 4);
    old.render(b.data(), 257 * 4, 0, 64);
    CHECK(old.status().submitted_frames == 257);
    old.interrupt();
    old.stop();
    CHECK(old.status().state == State::interrupted);
    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    source.wire.clear();
    frame[5] |= 5;
    source.push(frame);
    b.assign(b.size(), 0xaa);
    old.render(b.data(), 257 * 4, 257, 321);
    CHECK(b == Bytes(b.size(), 0xaa) && old.status().submitted_frames == 257);
    Ac3Delivery next;
    CHECK(next.prime(source.queue));
    next.render(b.data(), 257 * 4, 888, 999);
    CHECK(!std::memcmp(b.data(), source.wire.data(), b.size()));
    CHECK(next.status().first_output_sample == 999 && next.status().submitted_frames == 257);
    const auto last = b;
    next.render(b.data(), 257 * 4, 1145, 1257); // One dropped frame.
    CHECK(next.status().state == State::discontinuity && b == last);

    for (const auto size : {0u, 5u, 8u}) {
        Source invalid;
        invalid.push(frame);
        Ac3Delivery out;
        CHECK(out.prime(invalid.queue));
        out.render(b.data(), size, 0, size == 8 ? std::numeric_limits<double>::quiet_NaN() : 0.0);
        CHECK(out.status().state == (size == 8 ? State::discontinuity : State::interrupted));
        CHECK(out.status().submitted_frames == 0 && b == last);
    }
}

void starvation() {
    Source source;
    source.push(eac3_fixture::ac3_mono());
    Ac3Delivery out;
    CHECK(out.prime(source.queue));
    Bytes b(1600 * 4, 0xaa);
    out.render(b.data(), 1600 * 4, 0, 64);
    CHECK(out.status().state == State::underrun && out.status().submitted_frames == 1536);
    CHECK(!std::memcmp(b.data(), source.wire.data(), source.wire.size()));
    CHECK(std::all_of(b.data() + 6144, b.data() + b.size(), [](auto byte) { return byte == 0xaa; }));
    source.push(eac3_fixture::ac3_mono());
    b.assign(b.size(), 0xcc);
    out.render(b.data(), 1600 * 4, 1600, 1664);
    CHECK(out.status().submitted_frames == 1536 && b == Bytes(b.size(), 0xcc));
}

void wakeup_clock() {
    for (const auto second : {0.0, 900.0, 1430.5}) {
        Source source;
        source.push(eac3_fixture::ac3_mono());
        source.finish();
        Ac3Delivery out;
        CHECK(out.prime(source.queue));
        Bytes block(512 * 4);
        out.render(block.data(), 2048, 900, 1024);
        block.assign(block.size(), 0xcc);
        out.render(block.data(), 2048, second, 1536);
        if (second <= 900) {
            CHECK(out.status().state == State::discontinuity);
            CHECK(out.status().submitted_frames == 512 && block == Bytes(block.size(), 0xcc));
            continue;
        }
        // Scheduling jitter changes the wakeup interval, not the output interval.
        out.render(block.data(), 2048, 1888, 2048);
        out.render(block.data(), 2048, 2496, 2560);
        CHECK(out.status().state == State::running && out.status().submitted_frames == 1536);
        // Freeze during drain, before inNow reaches the final queued sample.
        out.render(block.data(), 2048, 2496, 3072);
        CHECK(out.status().state == State::discontinuity && out.status().submitted_frames == 1536);
    }
}

} // namespace

int main() try {
    selection();
    callbacks({512});
    callbacks({257, 255, 300, 303});
    callbacks({1536});
    callbacks({4103, 2088});
    interruptions();
    starvation();
    wakeup_clock();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}

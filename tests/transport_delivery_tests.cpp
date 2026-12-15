// SPDX-License-Identifier: Apache-2.0
#include <ooa/transport.h>
#include "fixtures/dts_audio.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace {
// Count only the calling thread. The producer can allocate while a read runs.
thread_local std::size_t allocations{}, releases{};
}

void* operator new(std::size_t size) {
    ++allocations;
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    if (p) ++releases;
    std::free(p);
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }

namespace {
using dts_fixture::Bytes;
using Units = std::vector<Bytes>;
using Clock = std::chrono::steady_clock;
ooa_transport_api_v1 api{};

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    std::exit(EXIT_FAILURE); \
} } while (false)

// Mono Core at 384 kb/s. Each 256-sample subframe contains an independently
// identifiable sequence of signed samples in the first subband.
Bytes core(unsigned samples, unsigned tag) {
    dts_fixture::Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7e); b.put(7, samples / 32 - 1); b.put(14, samples - 1);
    b.put(6, 0); b.put(4, 13); b.put(5, 10); b.put(14, 0); b.put(4, 7); b.put(11, 0);
    b.put(4, samples / 256 - 1); b.put(3, 0);
    b.put(5, 0); b.put(5, 1); b.put(5, 0); b.put(3, 6); b.put(3, 6); b.put(24, 0xffffff);
    for (unsigned sf = 0; sf < samples / 256; ++sf) {
        b.put(7, 0); b.put(10, 11 << 5); b.put(7, 110);
        for (unsigned i = 0; i < 8; ++i) b.put(8, tag + 8 * sf + i);
        b.put(16, 0xffff);
    }
    b.data.resize(samples);
    return b.data;
}

// The 48 kHz major sync starts at tick -40. Each following AU starts
// 32 bytes before a MAT trailer, closing two periods and leaving a tail.
Units mat() {
    Units units{{0x80, 0x1b, 0xff, 0xd8, 0xf8, 0x72, 0x6f, 0xba, 0, 7, 0x80, 0x0f, 0xb7, 0x52, 0, 0,
                 0, 0, 0x8c, 0x7f, 0x10, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0x4c, 0xa0, 0x20, 0x0a,
                 0xf1, 0xea, 0, 0, 1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0xd2, 0x80, 0xf3, 0xd8}};
    for (unsigned i = 0; i < 40; ++i) {
        const auto timing = static_cast<std::uint16_t>(1879 + i * 1920);
        dts_fixture::Bits b;
        b.put(16, 150); b.put(16, timing); b.put(16, 0x4093);
        unsigned parity = 15;
        for (auto byte : b.data) parity ^= byte ^ (byte >> 4);
        b.data[0] |= static_cast<std::uint8_t>(parity << 4);
        for (unsigned j = 6; j < 300; ++j) b.put(8, i + j);
        units.push_back(std::move(b.data));
    }
    return units;
}

ooa_transport_status submit(ooa_transport* h, const Bytes& unit, ooa_transport_result& result) {
    return unit.empty() ? api.finish(h, &result)
                        : api.push(h, unit.data(), static_cast<std::uint32_t>(unit.size()), &result);
}

struct Reference {
    Bytes bytes;
    std::uint32_t rate{}, channels{}, first_period{};

    Reference(unsigned format, const Units& units) {
        ooa_transport* h{};
        const auto before = allocations;
        CHECK(api.create(format, &h) == OOA_TRANSPORT_OK);
        CHECK(allocations != before); // Confirm the linked host uses the counted allocation functions.
        for (const auto& unit : units) {
            ooa_transport_result result{};
            CHECK(submit(h, unit, result) == OOA_TRANSPORT_OK);
            for (const auto& b : std::span(result.bursts, result.burst_count)) {
                if (bytes.empty()) {
                    rate = b.carrier_rate_hz;
                    channels = b.carrier_channels;
                    first_period = b.carrier_frames;
                }
                CHECK(rate == b.carrier_rate_hz && channels == b.carrier_channels);
                CHECK(b.byte_count == 2 * channels * b.carrier_frames);
                bytes.insert(bytes.end(), b.bytes, b.bytes + b.byte_count);
            }
        }
        const auto prior = releases;
        api.destroy(h);
        CHECK(releases != prior && first_period);
    }
};

struct Consumer {
    ooa_transport* handle;
    const Reference& reference;
    std::size_t cursor{};
    std::array<std::uint8_t, 65537> buffer{};

    ooa_transport_status read(std::uint32_t capacity) {
        CHECK(capacity < buffer.size());
        std::memset(buffer.data(), 0xa5, capacity + 1);
        ooa_transport_delivery d{1, 1, 1, 1, 1};
        const auto a = allocations, r = releases;
        const auto status = api.read_output(handle, buffer.data(), capacity, &d);
        CHECK(allocations == a && releases == r);
        CHECK(d.byte_count <= capacity);
        for (auto i = d.byte_count; i <= capacity; ++i) CHECK(buffer[i] == 0xa5);
        if (status == OOA_TRANSPORT_OK) {
            const auto stride = 2 * reference.channels;
            CHECK(d.carrier_channels == reference.channels && d.carrier_rate_hz == reference.rate);
            CHECK(d.first_carrier_frame == cursor / stride && d.carrier_frames > 0);
            CHECK(d.byte_count == std::size_t{d.carrier_frames} * stride && cursor + d.byte_count <= reference.bytes.size());
            CHECK(std::memcmp(buffer.data(), reference.bytes.data() + cursor, d.byte_count) == 0);
            cursor += d.byte_count;
        } else {
            CHECK(!d.first_carrier_frame && !d.carrier_frames && !d.byte_count && !d.carrier_channels && !d.carrier_rate_hz);
        }
        return status;
    }
};

void transfer(unsigned format, Units units) {
    units.emplace_back(); // finish
    const Reference ref(format, units);
    ooa_transport* h{};
    CHECK(api.create(format, &h) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(h, 3) == OOA_TRANSPORT_OK);
    Consumer consumer{h, ref};
    const auto stride = 2 * ref.channels;
    CHECK(consumer.read(stride) == OOA_TRANSPORT_NEED_INPUT);

    const auto deadline = Clock::now() + std::chrono::seconds(10);
    const auto retry = [&] {
        CHECK(Clock::now() < deadline);
        std::this_thread::yield();
    };
    std::atomic<bool> full{};
    std::thread producer([&] {
        for (const auto& unit : units) {
            ooa_transport_result result{};
            while (true) {
                const auto status = submit(h, unit, result);
                if (status == OOA_TRANSPORT_OK) break;
                CHECK(status == OOA_TRANSPORT_OUTPUT_FULL && !result.burst_count);
                full.store(true, std::memory_order_release);
                retry();
            }
        }
    });

    // Wait for the first failed push to guarantee a full queue before
    // testing an undersized read and a request spanning two periods.
    while (!full.load(std::memory_order_acquire)) retry();
    CHECK(consumer.read(stride - 1) == OOA_TRANSPORT_INVALID_ARGUMENT);
    const auto crossing = (ref.first_period + 17) * stride;
    CHECK(consumer.read(crossing + 1) == OOA_TRANSPORT_OK && consumer.cursor == crossing);
    constexpr unsigned sizes[]{1, 63, 257, 4095, 11, 1027};
    for (unsigned i = 0;; ++i) {
        const auto status = consumer.read((sizes[i % std::size(sizes)] + 1) * stride - 1);
        if (status == OOA_TRANSPORT_END) break;
        if (status == OOA_TRANSPORT_NEED_INPUT) retry();
        else CHECK(status == OOA_TRANSPORT_OK);
    }
    producer.join();
    CHECK(consumer.cursor == ref.bytes.size());

    // A rejected AU invalidates the rest of a partially read period.
    // Reuse the prepared queue and repeat the first read on the new clock.
    if (format == OOA_TRANSPORT_DTS_CORE) {
        ooa_transport_result result{};
        CHECK(api.reset(h) == OOA_TRANSPORT_OK);
        CHECK(submit(h, units.front(), result) == OOA_TRANSPORT_OK);
        consumer.cursor = 0;
        CHECK(consumer.read(stride) == OOA_TRANSPORT_OK);
        CHECK(api.push(h, units[1].data(), 5, &result) == OOA_TRANSPORT_REJECTED);
        CHECK(consumer.read(stride) == OOA_TRANSPORT_INVALID_STATE);
        CHECK(api.reset(h) == OOA_TRANSPORT_OK);
        CHECK(consumer.read(stride) == OOA_TRANSPORT_NEED_INPUT);
    }
    api.destroy(h);
}
} // namespace

int main() {
    CHECK(ooa_transport_get_api(1, 2, sizeof(api), &api) == OOA_TRANSPORT_OK);
    Units units;
    for (unsigned i = 0; i < 256; ++i) units.push_back(core(512u << (i % 3), i));
    transfer(OOA_TRANSPORT_DTS_CORE, std::move(units));
    Units hd;
    for (unsigned i = 0; i < 64; ++i) {
        const auto samples = 512u << (i % 4);
        auto au = core(samples, i);
        const auto exss = dts_fixture::exss(2, 16, true, false, samples);
        au.insert(au.end(), exss.begin(), exss.end());
        hd.push_back(std::move(au));
    }
    transfer(OOA_TRANSPORT_DTS_HD_2CH, std::move(hd));
    transfer(OOA_TRANSPORT_TRUEHD_MAT, mat());
    return 0;
}

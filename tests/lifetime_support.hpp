// SPDX-License-Identifier: Apache-2.0
// Shared checks and measurements for the long-stream lifetime tests.
#pragma once

#include <ooa/ooa.h>

#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#if defined(__clang__)
#if __has_feature(address_sanitizer)
#include <sanitizer/allocator_interface.h>
#define OOA_TEST_ASAN_ALLOCATOR
#endif
#elif defined(__GNUC__) && defined(__SANITIZE_ADDRESS__)
// GCC's libasan exports this function but may omit allocator_interface.h.
extern "C" std::size_t __sanitizer_get_current_allocated_bytes();
#define OOA_TEST_ASAN_ALLOCATOR
#endif

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

#define CHECK(expr) do { if (!(expr)) throw std::runtime_error(std::to_string(__LINE__) + " " #expr); } while (false)

namespace lifetime {

// FNV-1a over 64-bit words.
struct Digest {
    std::uint64_t value{14695981039346656037ull};

    void add(std::uint64_t word) { value = (value ^ word) * 1099511628211ull; }
    void add_sample(float sample) { add(std::bit_cast<std::uint32_t>(sample)); }
    void add_bytes(std::span<const std::uint8_t> bytes) {
        add(bytes.size());
        for (auto byte : bytes) add(byte);
    }
    bool operator==(const Digest&) const = default;
};

template<class T>
T view() {
    T result{};
    result.struct_size = sizeof(T);
    return result;
}

// The caller primes the entire output with NaNs and retries the same frame
// with the full capacity for comparison against uninterrupted playback.
inline void short_output(const ooa_api_v1& api, ooa_renderer* renderer, const ooa_frame* frame,
                         ooa_audio_buffer buffer, std::uint32_t samples) {
    buffer.frame_capacity = samples - 1;
    auto result = view<ooa_render_result>();
    CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_BUFFER_TOO_SMALL);
    CHECK(result.required_frames == samples && !result.committed_frames && !result.output_frames);
    for (std::uint32_t ch = 0; ch < buffer.channel_count; ++ch)
        for (std::uint32_t i = 0; i < samples; ++i) CHECK(std::isnan(buffer.planes[ch][i]));
}

// Compare equivalent points in one process after warm-up. ASan reports
// live allocations, excluding freed pages cached by the allocator.
struct LiveAllocations {
#ifdef OOA_TEST_ASAN_ALLOCATOR
    std::size_t baseline{}, peak_growth{}, observations{};
#endif
    void observe() {
#ifdef OOA_TEST_ASAN_ALLOCATOR
        const auto live = __sanitizer_get_current_allocated_bytes();
        if (observations++ == 0) baseline = live;
        if (live > baseline && live - baseline > peak_growth) peak_growth = live - baseline;
#endif
    }

    void check([[maybe_unused]] std::string_view phase, [[maybe_unused]] std::size_t limit_samples) const {
#ifdef OOA_TEST_ASAN_ALLOCATOR
        std::cout << phase << " observations=" << observations << " live_growth_bytes=" << peak_growth
                  << " limit_bytes=" << limit_samples * sizeof(float) << '\n';
        CHECK(observations >= 2 && peak_growth < limit_samples * sizeof(float));
#endif
    }
};

// All readers and renderers are gone. The only remaining reference to each
// distinct decoded PCM block belongs to its held frame.
template<class Frame>
void release_held([[maybe_unused]] const ooa_api_v1& api, Frame& held) {
#ifdef OOA_TEST_ASAN_ALLOCATOR
    auto info = view<ooa_frame_info>();
    CHECK(api.frame_info(held.get(), &info) == OOA_OK);
    const auto pcm = std::size_t{info.sample_count} * info.signal_count * sizeof(float);
    const auto before = __sanitizer_get_current_allocated_bytes();
#endif
    held.reset();
#ifdef OOA_TEST_ASAN_ALLOCATOR
    CHECK(__sanitizer_get_current_allocated_bytes() + pcm <= before);
#endif
}

template<class Round>
void cancellation_cycles(std::size_t plane_samples, Round&& cancel) {
    LiveAllocations live;
    for (unsigned i = 0; i <= 8; ++i) {
        cancel();
        live.observe(); // All handles destroyed, first round warms lazy initialization.
    }
    live.check("cancelled", plane_samples);
}

// Report the process high-water mark as well as the current reading, so
// temporary allocations between checkpoints can show up in the long runs.
inline void checkpoint(std::string_view phase, std::uint32_t cycle, std::string_view unit, std::uint64_t position) {
    std::cout << phase << " cycle=" << cycle << ' ' << unit << '=' << position;
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    CHECK(task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS &&
          count >= TASK_VM_INFO_REV1_COUNT);
    std::cout << " rss_bytes=" << info.resident_size << " footprint_bytes=" << info.phys_footprint
              << " peak_rss_bytes=" << info.resident_size_peak;
#elif defined(__linux__)
    std::ifstream statm{"/proc/self/statm"};
    std::uint64_t virtual_pages{}, resident_pages{};
    CHECK(statm >> virtual_pages >> resident_pages);
    const auto page_size = sysconf(_SC_PAGESIZE);
    CHECK(page_size > 0);
    struct rusage usage{};
    CHECK(getrusage(RUSAGE_SELF, &usage) == 0);
    std::cout << " rss_bytes=" << resident_pages * static_cast<std::uint64_t>(page_size)
              << " peak_rss_bytes=" << static_cast<std::uint64_t>(usage.ru_maxrss) * 1024;
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX info{};
    info.cb = static_cast<DWORD>(sizeof(info));
    CHECK(K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&info), info.cb));
    std::cout << " working_set_bytes=" << info.WorkingSetSize << " private_commit_bytes=" << info.PrivateUsage
              << " peak_working_set_bytes=" << info.PeakWorkingSetSize;
#else
    std::cout << " memory=unavailable";
#endif
    std::cout << std::endl;
}

// The optional count argument; a count makes the run record memory.
inline std::uint32_t parse_count(std::string_view text, std::uint32_t minimum) {
    std::uint32_t count{};
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), count);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || count < minimum)
        throw std::runtime_error("invalid count " + std::string(text) + ", at least " + std::to_string(minimum));
    return count;
}

} // namespace lifetime

// SPDX-License-Identifier: Apache-2.0
// Shared parts of the long-stream lifetime tests: an order-sensitive digest,
// process memory snapshots and the optional units-per-cycle argument.
#pragma once

#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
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

// One line of current process memory, in bytes, for the platforms the long
// runs record; other platforms mark the values unavailable. unit names the
// position's unit, such as au or sample.
inline void checkpoint(std::string_view phase, std::uint32_t cycle, std::string_view unit, std::uint64_t position) {
    std::cout << phase << " cycle=" << cycle << ' ' << unit << '=' << position;
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    CHECK(task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS &&
          count >= TASK_VM_INFO_REV1_COUNT);
    std::cout << " rss_bytes=" << info.resident_size << " footprint_bytes=" << info.phys_footprint;
#elif defined(__linux__)
    std::ifstream statm{"/proc/self/statm"};
    std::uint64_t virtual_pages{}, resident_pages{};
    CHECK(statm >> virtual_pages >> resident_pages);
    const auto page_size = sysconf(_SC_PAGESIZE);
    CHECK(page_size > 0);
    std::cout << " rss_bytes=" << resident_pages * static_cast<std::uint64_t>(page_size);
#elif defined(_WIN32)
    PROCESS_MEMORY_COUNTERS_EX info{};
    info.cb = static_cast<DWORD>(sizeof(info));
    CHECK(K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&info), info.cb));
    std::cout << " working_set_bytes=" << info.WorkingSetSize << " private_commit_bytes=" << info.PrivateUsage;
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

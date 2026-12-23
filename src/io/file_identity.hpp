// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "error.hpp"
#include <filesystem>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#endif

namespace ooa::io {

// Opening another decoder by path must not switch an existing cursor to a
// replacement file. The caller keeps the source immutable while it is open.
struct FileIdentity {
    uint64_t device, file, bytes;
    int64_t modified, fraction, changed, change_fraction;
    bool operator==(const FileIdentity&) const = default;

    static FileIdentity read(const std::filesystem::path& path) {
#ifdef _WIN32
        const auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) fail(OOA_IO_ERROR, "stat", "cannot open source file");
        BY_HANDLE_FILE_INFORMATION s{};
        FILE_BASIC_INFO times{};
        const auto ok = GetFileInformationByHandle(handle, &s) &&
                        GetFileInformationByHandleEx(handle, FileBasicInfo, &times, sizeof(times));
        CloseHandle(handle);
        if (!ok) fail(OOA_IO_ERROR, "stat", "cannot identify source file");
        const auto join = [](DWORD high, DWORD low) { return (uint64_t{high} << 32) | low; };
        return {s.dwVolumeSerialNumber, join(s.nFileIndexHigh, s.nFileIndexLow),
                join(s.nFileSizeHigh, s.nFileSizeLow), times.LastWriteTime.QuadPart, 0, times.ChangeTime.QuadPart, 0};
#else
        struct stat s{};
        if (::stat(path.c_str(), &s)) fail(OOA_IO_ERROR, "stat", "cannot identify source file");
#ifdef __APPLE__
        const auto stamp = s.st_mtimespec, change = s.st_ctimespec;
#else
        const auto stamp = s.st_mtim, change = s.st_ctim;
#endif
        return {static_cast<uint64_t>(s.st_dev), s.st_ino, static_cast<uint64_t>(s.st_size),
                stamp.tv_sec, stamp.tv_nsec, change.tv_sec, change.tv_nsec};
#endif
    }

    void verify(const std::filesystem::path& path) const {
        if (*this != read(path)) fail(OOA_IO_ERROR, "source", "source file changed");
    }
};

} // namespace ooa::io

// SPDX-License-Identifier: Apache-2.0
// A main() for the fuzz targets where libFuzzer is not linked (GCC, MSVC, or a
// Clang build without OOA_BUILD_FUZZERS): it runs every file named on the
// command line, and every file in a named directory, through the target once.
// CTest uses it to replay the seed corpus and the saved regressions. Options
// that start with '-' (libFuzzer's) are ignored. No arguments runs only the empty input.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#ifdef _WIN32
#include <stdlib.h>
#endif

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

bool run(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (size < 0) {
        std::fprintf(stderr, "cannot open %s\n", path.string().c_str());
        return false;
    }
    std::vector<std::uint8_t> input(static_cast<std::size_t>(size));
    if (size && !in.seekg(0).read(reinterpret_cast<char*>(input.data()), size)) {
        std::fprintf(stderr, "cannot read %s\n", path.string().c_str());
        return false;
    }
    LLVMFuzzerTestOneInput(input.empty() ? nullptr : input.data(), input.size());
    return true;
}

} // namespace

int main(int argc, char** argv) try {
#ifdef _WIN32
    // An uncaught exception ends the test without an error-report dialog.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    bool has_path = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.starts_with('-'))
            continue;
        const std::filesystem::path path(arg);
        has_path = true;
        if (std::filesystem::is_directory(path)) {
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(path))
                if (entry.is_regular_file() && entry.path().filename().string().front() != '.' &&
                    entry.path().extension() != ".md")
                    files.push_back(entry.path());
            if (files.empty()) {
                std::fprintf(stderr, "no samples in %s\n", arg.c_str());
                return 1;
            }
            std::ranges::sort(files);
            for (const auto& file : files)
                if (!run(file))
                    return 1;
        } else if (!std::filesystem::is_regular_file(path)) {
            std::fprintf(stderr, "expected a file or directory: %s\n", arg.c_str());
            return 1;
        } else if (!run(path)) {
            return 1;
        }
    }
    if (argc > 1 && !has_path) {
        std::fprintf(stderr, "expected a sample path after options\n");
        return 1;
    }
    LLVMFuzzerTestOneInput(nullptr, 0);
    return 0;
} catch (const std::filesystem::filesystem_error& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}

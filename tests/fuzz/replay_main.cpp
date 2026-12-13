// SPDX-License-Identifier: Apache-2.0
// A main() for the fuzz targets where libFuzzer is not linked (GCC, MSVC, or a
// Clang build without OOA_BUILD_FUZZERS): it runs every file named on the
// command line, and every file in a named directory, through the target once.
// CTest uses it to replay the seed corpus and the saved regressions. Options
// that start with '-' (libFuzzer's) are ignored; a missing directory is empty.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#ifdef _WIN32
#include <stdlib.h>
#endif

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace {

bool run(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "cannot read %s\n", path.string().c_str());
        return false;
    }
    const std::vector<char> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    // A copy the size of the input, so reads past its end are seen.
    std::vector<std::uint8_t> input(bytes.begin(), bytes.end());
    LLVMFuzzerTestOneInput(input.empty() ? nullptr : input.data(), input.size());
    return true;
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // An uncaught exception ends the test without an error-report dialog.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    bool ok = true;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.starts_with('-'))
            continue;
        const std::filesystem::path path(arg);
        std::error_code error;
        if (std::filesystem::is_directory(path, error)) {
            std::vector<std::filesystem::path> files;
            for (const auto& entry : std::filesystem::recursive_directory_iterator(path))
                if (entry.is_regular_file() && entry.path().filename().string().front() != '.' &&
                    entry.path().extension() != ".md")
                    files.push_back(entry.path());
            std::ranges::sort(files);
            for (const auto& file : files)
                ok = run(file) && ok;
        } else if (std::filesystem::exists(path, error)) {
            ok = run(path) && ok;
        }
    }
    // The empty input is always worth one run.
    LLVMFuzzerTestOneInput(nullptr, 0);
    return ok ? 0 : 1;
}

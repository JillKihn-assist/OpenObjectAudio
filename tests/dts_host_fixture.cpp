// SPDX-License-Identifier: Apache-2.0
#include "fixtures/dts_audio.hpp"
#include "fixtures/dts_uhd_object_stream.hpp"
#include "fixtures/dts_uhd_multipoint.hpp"

#include <filesystem>
#include <fstream>

using namespace dts_fixture;

static Bytes presentation(Heights mode) {
    auto bytes = core(192, true);
    const auto extension = exss(8, 24, true, true, 512, true, mode);
    bytes.insert(bytes.end(), extension.begin(), extension.end());
    return bytes;
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::filesystem::path root(argv[1]);
    std::filesystem::create_directories(root);
    const auto write = [&](const char* name, const Bytes& bytes, unsigned count) {
        std::ofstream file(root / name, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        while (count--) file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        file.close();
    };
    write("objects.dtsuhd", dts_uhd_fixture::frame(1024), 2);
    write("objects-44100.dtsuhd", dts_uhd_fixture::frame(1024, true, {1, 0, 6}), 2);
    write("objects-88200.dtsuhd", dts_uhd_fixture::frame(1024, true, {1, 1, 7}), 2);
    write("double-rate.dtsuhd", dts_uhd_fixture::frame(1024, true, {2, 1, 13}), 2);
    write("heights.dtsuhd", dts_uhd_fixture::frame(1024, true), 1);
    const auto update = dts_uhd_fixture::surround_update();
    const auto movement = [&](dts_uhd_fixture::Smoothing smoothing) {
        auto bytes = dts_uhd_fixture::frame(512, false, {}, smoothing);
        bytes.insert(bytes.end(), update.begin(), update.end());
        return bytes;
    };
    write("movement.dtsuhd", movement({0, 0}), 1);
    write("smooth.dtsuhd", movement({22, 31}), 1);
    write("multipoint.dtsuhd", dts_uhd_fixture::multipoint(), 1);
    Bytes sweep;
    for (unsigned code = 0; code < 32; ++code) {
        const auto unit = dts_uhd_fixture::frame(1024, false, {}, {31 - code, code});
        sweep.insert(sweep.end(), unit.begin(), unit.end());
    }
    write("coefficients.dtsuhd", sweep, 1);
    write("fixed.dts", presentation(Heights::original), 3);
    write("core.dts", core(), 3);
    write("residual.dts", presentation(Heights::residual_bed), 1);
}

// SPDX-License-Identifier: Apache-2.0
#include "fixtures/dts_mode1.hpp"
#include "fixtures/dts_uhd_object_stream.hpp"
#include "fixtures/dts_uhd_multipoint.hpp"
#include "fixtures/dts_uhd_groups.hpp"
#include "fixtures/dts_uhd_point_activity.hpp"
#include "fixtures/dts_uhd_split.hpp"

#include <filesystem>
#include <fstream>

using namespace dts_fixture;

static Bytes presentation(Heights mode) {
    auto bytes = core(192, true);
    const auto extension = exss(8, 24, true, true, 512, true, mode);
    bytes.insert(bytes.end(), extension.begin(), extension.end());
    return bytes;
}

static Bytes scale_sweep() {
    using namespace dts_uhd_fixture::group_data;
    Bytes stream;
    const auto append = [&](const Bytes& au) { stream.insert(stream.end(), au.begin(), au.end()); };
    for (int mask = 15; mask >= 0; --mask) {
        auto sync = header(false, {7, 11}); // Supply the sync fields explicitly.
        unsigned bit = 8;
        for (unsigned code : {19, 0, 25, 31}) {
            sync.put(1, (mask & bit) != 0);
            if (mask & bit) sync.put(5, code);
            bit >>= 1;
        }
        sync.put(2, 0);
        source(sync, 1, {100}, 60, false);
        source(sync, 0, {140}, 54, false);
        append(access_unit(std::move(sync.data), 0));
        auto next = header(false, {11, 7});
        next.put(5, 0b11000); // Hold positions, gains and smoothing.
        next.put(5, 0b11000);
        append(access_unit(std::move(next.data), 1));
    }
    return stream;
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
    write("groups.dtsuhd", dts_uhd_fixture::groups(), 1);
    write("shared.dtsuhd", dts_uhd_fixture::shared(), 1);
    write("scales.dtsuhd", scale_sweep(), 1);
    write("point-activity.dtsuhd", dts_uhd_fixture::point_activity(), 1);
    write("split.dtsuhd", dts_uhd_fixture::split_frame({.band_crc = 2}), 2);
    write("multipoint.dtsuhd", dts_uhd_fixture::multipoint(), 1);
    Bytes sweep;
    for (unsigned code = 0; code < 32; ++code) {
        const auto unit = dts_uhd_fixture::frame(1024, false, {}, {31 - code, code});
        sweep.insert(sweep.end(), unit.begin(), unit.end());
    }
    write("coefficients.dtsuhd", sweep, 1);
    write("d0-lcr.dts", mode1::stream(3, mode1::Mapping::components), 1);
    write("d4-mixed.dts", mode1::stream(5, mode1::Mapping::mixed), 1);
    Bytes history;
    for (unsigned i = 0; i < 8; ++i) {
        const auto ext = mode1::tail(5, i % 2, 58, mode1::Mapping::mixed);
        mode1::append(history, mode1::packet(ext, i == 2, sample, false, i != 1));
    }
    write("d4-history.dts", history, 1);
    // AU 2 fits the signed 24-bit domain with the incoming position ramp.
    // Decoded in isolation the inverse fold exceeds negative full scale.
    Bytes ramp;
    for (unsigned i = 0; i < 4; ++i) {
        auto ext = mode1::tail(2, 1 - i % 2, 58, mode1::Mapping::position);
        mode1::append(ramp, mode1::packet(ext, false, [i](unsigned channel, unsigned t) {
            return i == 2 && channel == 1 && t == 2 ? -8388608 + 37500 : sample(channel, t);
        }));
    }
    write("d1-ramp.dts", ramp, 1);
    write("d0-51.dts", mode1::stream(1, mode1::Mapping::five_one), 1);
    write("d1-position.dts", mode1::stream(2, mode1::Mapping::position), 1);
    write("d0.dts", mode1::stream(1), 1);
    write("d1.dts", mode1::stream(2), 1);
    write("d3.dts", mode1::stream(4), 1);
    write("fixed.dts", presentation(Heights::original), 3);
    write("bed-only.dts", presentation(Heights::none), 1);
    write("core.dts", core(), 3);
    Bytes varying;
    for (unsigned amplitude : {16u, 4u, 9u}) {
        const auto unit = core(192, false, amplitude);
        varying.insert(varying.end(), unit.begin(), unit.end());
    }
    write("core-varying.dts", varying, 1);
    write("residual.dts", presentation(Heights::residual_bed), 1);
}

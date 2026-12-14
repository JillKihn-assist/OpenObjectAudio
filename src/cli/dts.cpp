// SPDX-License-Identifier: Apache-2.0
#include "dts.hpp"
#include <array>
#include <fstream>
#include <iostream>

namespace cli {
namespace fs = std::filesystem;

bool is_dts_uhd(const fs::path &path) {
    if (path.extension() == ".dtsuhd") return true;
    if (!fs::is_regular_file(path)) return false;
    std::ifstream file(path, std::ios::binary);
    std::array<uint8_t, 4> head;
    return file.read(reinterpret_cast<char *>(head.data()), head.size()) &&
           head == std::array<uint8_t, 4>{0x40, 0x41, 0x1b, 0xf2};
}

namespace {
json::object object_frame(const ooa_api_v1 &api, const ooa_frame *frame, const ooa_frame_info &info) {
    auto dts = sized<ooa_dts_info>();
    require(api.dts_frame_info(frame, &dts), "dts_frame_info");
    std::vector<Plane> planes;
    auto scene = frame_metadata(api, frame, info, planes);
    // A point object binds one waveform. OAMD slots and JOC rows apply
    // only to native OAMD elements in the generic metadata report.
    json::array objects;
    for (auto &item : scene.at("elements").as_array()) {
        auto &e = item.as_object();
        json::object point{{"id", e.at("id")}, {"kind", e.at("kind")}, {"signals", std::move(e.at("signals"))}};
        if (const auto *lambda = e.if_contains("gain_smoothing")) point["gain_smoothing"] = *lambda;
        objects.push_back(std::move(point));
    }
    return {{"type", "frame"},
            {"epoch", info.epoch},
            {"au", info.access_unit},
            {"source_byte", info.source_byte_offset},
            {"access_unit_bytes", dts.access_unit_bytes},
            {"dts_profile", dts.profile},
            {"profile", info.profile},
            {"start_sample", info.start_sample},
            {"sample_count", info.sample_count},
            {"sample_rate", info.sample_rate},
            {"scene_bound", bool(info.scene_bound)},
            {"signal_ids", std::move(scene.at("signal_ids"))},
            {"elements", std::move(objects)},
            {"updates", std::move(scene.at("updates"))}};
}
} // namespace

void read_dts_uhd(const ooa_api_v1 &api, const fs::path &path, uint64_t epoch,
                  const std::function<void(const ooa_frame *, const ooa_frame_info &, json::object)> &consume) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open DTS-UHD input: " + path.string());
    auto config = sized<ooa_dts_config>();
    config.epoch = epoch;
    config.input_mode = OOA_BYTE_STREAM;
    config.presentation = OOA_DTS_UHD_OBJECTS;
    ooa_dts_reader *handle{};
    require(api.dts_create(&config, &handle), "dts_create");
    std::unique_ptr<ooa_dts_reader, decltype(api.dts_destroy)> reader(handle, api.dts_destroy);
    std::array<uint8_t, 32768> buffer;
    std::span<const uint8_t> remaining;
    for (;;) {
        if (remaining.empty() && !file.eof()) {
            file.read(reinterpret_cast<char *>(buffer.data()), buffer.size());
            if (file.bad() || (file.fail() && !file.eof())) throw std::runtime_error("DTS-UHD input read failed");
            remaining = std::span(buffer).first(static_cast<size_t>(file.gcount()));
        }
        ooa_frame *raw{};
        uint32_t used{};
        const bool finish = remaining.empty();
        const auto status = finish ? api.dts_finish(handle, &raw)
                                   : api.dts_push(handle, remaining.data(), static_cast<uint32_t>(remaining.size()),
                                                  &used, &raw);
        if (status == OOA_END) return;
        if (status != OOA_OK && status != OOA_NEED_INPUT) {
            auto d = sized<ooa_diagnostic>();
            if (api.dts_diagnostic(handle, &d) == OOA_OK) {
                auto row = diagnostic(d);
                row["operation"] = finish ? "dts_finish" : "dts_push";
                emit(std::cerr, std::move(row));
            }
            require(status, "DTS-UHD");
        }
        remaining = remaining.subspan(used);
        if (status == OOA_NEED_INPUT) continue;
        std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(raw, api.frame_release);
        auto info = sized<ooa_frame_info>();
        require(api.frame_info(frame.get(), &info), "frame_info");
        consume(frame.get(), info, object_frame(api, frame.get(), info));
    }
}
} // namespace cli

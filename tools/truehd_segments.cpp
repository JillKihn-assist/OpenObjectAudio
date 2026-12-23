// SPDX-License-Identifier: Apache-2.0
// Replays a host's fetch schedule against TruehdSegmentFeed. Each script line
// is one host call; each call prints one JSON line. Drained AUs are appended
// to OUTPUT/stretch-N.thd, one file per continuous timeline.
#include <ooa/truehd_segments.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {
constexpr auto usage =
    "ooa_truehd_segments SCRIPT OUTPUT_DIR\n"
    "  init PATH [TRACK_ID] | schedule N [discontinuity] | end | request\n"
    "  deliver TICKET PATH | fail TICKET | cancel TICKET | drop N | drain\n"
    "Paths are relative to the script. Prints one JSON line per call.\n";

const char* name(ooa::TruehdFeedStatus status) {
    using enum ooa::TruehdFeedStatus;
    switch (status) {
    case ok: return "ok";
    case duplicate: return "duplicate";
    case stale: return "stale";
    case invalid_data: return "invalid_data";
    case unsupported: return "unsupported";
    case fetch_failed: return "fetch_failed";
    case invalid_call: return "invalid_call";
    }
    return "?";
}

std::string quoted(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) >= 0x20) out += c;
    }
    return out + '"';
}

std::string json(const ooa::TruehdFeedResult& result) {
    std::ostringstream out;
    out << "{\"status\":\"" << name(result.status) << "\",\"segment\":" << result.segment
        << ",\"offset\":" << result.byte_offset << ",\"attempts_left\":" << result.attempts_left
        << ",\"message\":" << quoted(result.message) << '}';
    return out.str();
}

std::vector<std::uint8_t> load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(file), {}};
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << usage;
        return 2;
    }
    const std::filesystem::path script(argv[1]), output(argv[2]);
    std::ifstream lines(script);
    if (!lines) {
        std::cerr << "cannot read script\n";
        return 2;
    }
    ooa::TruehdSegmentFeed feed;
    std::map<std::uint64_t, std::ofstream> stretches;
    try {
        for (std::string line; std::getline(lines, line);) {
            std::istringstream words(line);
            std::string command;
            if (!(words >> command) || command.starts_with('#')) continue;
            const auto path = [&] {
                std::string relative;
                if (!(words >> relative)) throw std::runtime_error("missing path in: " + line);
                return script.parent_path() / relative;
            };
            const auto number = [&] {
                std::uint64_t value;
                if (!(words >> value)) throw std::runtime_error("missing number in: " + line);
                return value;
            };
            std::cout << "{\"command\":\"" << command << '"';
            if (command == "init") {
                const auto bytes = load(path());
                std::uint32_t track = 0;
                words >> track;
                std::cout << ",\"result\":" << json(feed.initialize(bytes, track));
                if (const auto& format = feed.format())
                    std::cout << ",\"track_id\":" << format->track_id << ",\"timescale\":" << format->timescale
                              << ",\"sample_rate\":" << format->sample_rate
                              << ",\"frames_per_au\":" << format->frames_per_au;
            } else if (command == "schedule") {
                const auto segment = number();
                std::string flag;
                words >> flag;
                if (!flag.empty() && flag != "discontinuity") throw std::runtime_error("unknown flag in: " + line);
                std::cout << ",\"result\":" << json(feed.schedule(segment, !flag.empty()));
            } else if (command == "end") {
                feed.end_of_stream();
            } else if (command == "request") {
                if (const auto request = feed.next_request())
                    std::cout << ",\"ticket\":" << request->ticket << ",\"segment\":" << request->segment
                              << ",\"attempt\":" << request->attempt;
                else
                    std::cout << ",\"none\":true";
            } else if (command == "deliver") {
                const auto ticket = number();
                std::cout << ",\"result\":" << json(feed.deliver(ticket, load(path())));
            } else if (command == "fail") {
                std::cout << ",\"result\":" << json(feed.fail(number()));
            } else if (command == "cancel") {
                std::cout << ",\"result\":" << json(feed.cancel(number()));
            } else if (command == "drop") {
                std::cout << ",\"result\":" << json(feed.drop_from(number()));
            } else if (command == "drain") {
                std::cout << ",\"units\":[";
                bool first = true;
                while (const auto unit = feed.next_unit()) {
                    auto& file = stretches[unit->stretch];
                    if (!file.is_open()) {
                        file.open(output / ("stretch-" + std::to_string(unit->stretch) + ".thd"), std::ios::binary);
                        if (!file) throw std::runtime_error("cannot write output");
                    }
                    file.write(reinterpret_cast<const char*>(unit->bytes.data()),
                               static_cast<std::streamsize>(unit->bytes.size()));
                    std::cout << (first ? "" : ",") << "[" << unit->segment << ',' << unit->segment_offset << ','
                              << unit->decode_time << ',' << unit->duration << ',' << unit->stretch << ','
                              << int(unit->stretch_start) << ',' << int(unit->major_sync) << ',' << unit->bytes.size()
                              << ']';
                    first = false;
                }
                std::cout << "],\"finished\":" << (feed.finished() ? "true" : "false")
                          << ",\"duplicate_fragments\":" << feed.duplicate_fragments() << ",\"error\":"
                          << (feed.error() ? json(*feed.error()) : "null");
            } else {
                throw std::runtime_error("unknown command: " + line);
            }
            std::cout << "}\n";
        }
    } catch (const std::exception& error) {
        std::cout.flush();
        std::cerr << error.what() << '\n';
        return 2;
    }
    return 0;
}

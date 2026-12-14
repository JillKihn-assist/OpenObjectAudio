// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_probe.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <string_view>
#include <utility>

namespace {
using namespace ooa;

void label(const OamdSlot& slot) {
    if (const auto* bed = std::get_if<OamdBedSlot>(&slot)) {
        constexpr const char* names[]{"L", "R", "C", "LFE", "Ls", "Rs", "Lb", "Rb", "Tfl",
                                      "Tfr", "Tsl", "Tsr", "Tbl", "Tbr", "Lw", "Rw", "LFE2"};
        std::cout << names[static_cast<unsigned>(bed->speaker)];
    } else if (const auto* isf = std::get_if<OamdIsfSlot>(&slot)) {
        std::cout << "MULZ"[static_cast<unsigned>(isf->ring)] << isf->number;
    } else {
        std::cout << "Obj" << std::get<OamdDynamicSlot>(slot).ordinal + 1;
    }
}

void report(const TruehdResult& result, const TruehdPresentations& map, unsigned dynamic) {
    const auto& unit = result.unit;
    std::cout << R"({"type":")" << (unit.major ? "major" : "minor")
              << R"(","offset":)" << result.byte_offset
              << R"(,"bytes":)" << unit.byte_count
              << R"(,"input_timing":)" << unit.input_timing
              << R"(,"output_sample":)" << unit.output_sample
              << R"(,"segment_bytes":[)";
    for (unsigned i = 0; i < map.substreams; ++i)
        std::cout << (i ? "," : "") << unit.segments[i].size();
    std::cout << R"(],"extra_bytes":)" << unit.extra_data.size();
    if (unit.major) {
        std::cout << R"(,"sample_rate":)" << map.sample_rate << R"(,"presentation_masks":[)";
        for (unsigned i = 0; i < map.masks.size(); ++i)
            std::cout << (i ? "," : "") << map.masks[i];
        std::cout << R"(],"dynamic_count":)" << dynamic << R"(,"fourth_slots":[)";
        for (unsigned i = 0; i < map.fourth.size(); ++i) {
            std::cout << (i ? ",\"" : "\"");
            label(map.fourth[i]);
            std::cout << '"';
        }
        std::cout << ']';
    }
    std::cout << "}\n";
}

int fail(std::string_view reason, std::uint64_t offset) {
    std::cerr << "TrueHD AU at byte " << offset << ": " << reason << '\n';
    return 1;
}

bool read_slots(const char* path, std::vector<OamdSlot>& slots) {
    // One standalone OAMD v0 payload, bounded separately from the input stream.
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = input.tellg();
    if (size <= 0 || size > 1024 * 1024) return false;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!input.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size)) return false;
    auto parsed = OamdDecoder{}.decode({bytes, 0, bytes.size() * 8});
    if (parsed.error != OamdError::none || parsed.frame.program.slots.empty()) return false;
    for (const auto& diagnostic : parsed.frame.issues) {
        if (diagnostic.issue == OamdIssue::unverified_nonstandard_order ||
            diagnostic.issue == OamdIssue::reserved_program_category) return false;
    }
    slots = std::move(parsed.frame.program.slots);
    return true;
}

constexpr auto usage =
    "ooa_truehd_probe [--units] [--require-fourth | --require-dynamic] [--oamd payload.bin] input.thd\n"
    "Inspect TrueHD FBA file headers as JSON Lines. No PCM decoding.\n"
    "--units includes minor syncs. --oamd compares declared slots against one raw OAMD payload.\n";
} // namespace

int main(int argc, char** argv) {
    bool all_units = false, require_fourth = false, require_dynamic = false;
    const char* path = nullptr;
    const char* oamd = nullptr;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help") {
            std::cout << usage;
            return 0;
        }
        if (arg == "--units") all_units = true;
        else if (arg == "--require-fourth") require_fourth = true;
        else if (arg == "--require-dynamic") require_dynamic = true;
        else if (arg == "--oamd" && !oamd && i + 1 < argc) oamd = argv[++i];
        else if (!path && !arg.starts_with('-')) path = argv[i];
        else {
            std::cerr << usage;
            return 2;
        }
    }
    if (!path) {
        std::cerr << usage;
        return 2;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        std::cerr << "Cannot open FBA file\n";
        return 2;
    }
    std::vector<OamdSlot> reference;
    if (oamd && !read_slots(oamd, reference)) {
        std::cerr << "Expected a raw OAMD v0 payload with verifiable slot order (1 byte to 1 MiB)\n";
        return 2;
    }

    TruehdProbe probe;
    std::uint64_t units{}, majors{}, last_major{}, prefix{};
    std::array<std::uint8_t, 16384> block;
    while (input.read(reinterpret_cast<char*>(block.data()), block.size()) || input.gcount()) {
        auto bytes = std::span(block).first(static_cast<std::size_t>(input.gcount()));
        // §5.2 gives priority to a major sync at byte 4 even if the length word
        // resembles the optional timestamp. Preserve the timestamp as raw hex.
        constexpr std::array<std::uint8_t, 4> fba{0xf8, 0x72, 0x6f, 0xba};
        if (!units && bytes.size() >= 2 && bytes[0] == 1 && bytes[1] == 0x10 &&
            (bytes.size() < 8 || !std::equal(fba.begin(), fba.end(), bytes.begin() + 4))) {
            if (bytes.size() < 16) return fail("short_timestamp", 0);
            constexpr auto digits = "0123456789abcdef";
            std::cout << R"({"type":"timestamp","raw":")";
            for (auto byte : bytes.first(16)) std::cout << digits[byte >> 4] << digits[byte & 15];
            std::cout << "\"}\n";
            prefix = 16;
            bytes = bytes.subspan(16);
        }
        while (!bytes.empty()) {
            auto result = probe.push(bytes);
            result.byte_offset += prefix;
            if (result.status == TruehdStatus::error) return fail(result.error, result.byte_offset);
            bytes = bytes.subspan(result.consumed_bytes);
            if (result.status == TruehdStatus::need_input) break;
            ++units;
            const auto& map = probe.presentations();
            if (result.unit.major) {
                if (majors && units != 2 && units - last_major < 8)
                    return fail("short_major_interval", result.byte_offset);
                last_major = units;
                ++majors;
                const auto dynamic = std::count_if(map.fourth.begin(), map.fourth.end(),
                    [](const auto& slot) { return std::holds_alternative<OamdDynamicSlot>(slot); });
                if ((oamd || require_fourth || require_dynamic) && !map.masks[3])
                    return fail("missing_fourth_presentation", result.byte_offset);
                if (require_dynamic && !dynamic) return fail("no_dynamic_objects", result.byte_offset);
                if (oamd && reference != map.fourth) return fail("oamd_slot_mismatch", result.byte_offset);
                report(result, map, static_cast<unsigned>(dynamic));
            } else if (units - last_major >= 128) {
                return fail("missing_major_sync", result.byte_offset);
            } else if (all_units) {
                report(result, map, 0);
            }
        }
    }
    if (input.bad()) {
        std::cerr << "FBA read error\n";
        return 2;
    }
    const auto end = probe.finish();
    if (end.status == TruehdStatus::error) return fail(end.error, prefix + end.byte_offset);
    const auto& map = probe.presentations();
    std::cout << R"({"type":"summary","scope":"headers","sample_rate":)" << map.sample_rate
              << R"(,"bytes":)" << prefix + end.byte_offset
              << R"(,"access_units":)" << units << R"(,"major_syncs":)" << majors
              << R"(,"nominal_samples":)" << units * map.samples_per_unit
              << R"(,"oamd_slots_checked":)" << (oamd ? "true" : "false") << "}\n";
    return std::cout.flush() ? 0 : 2;
}

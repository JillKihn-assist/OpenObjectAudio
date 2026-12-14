// SPDX-License-Identifier: Apache-2.0
#include "../src/platform/hdmi_formats.hpp"

#include <initializer_list>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using namespace ooa::hdmi;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Core Audio physical descriptors from https://github.com/mpv-player/mpv/issues/18783.
constexpr PhysicalFormat ac3{0x63616333, 0x4c, 48000, 48000, 48000, 2, 16, 4, 1536, 6144};
constexpr PhysicalFormat eac3{0x63632b33, 0x4c, 192000, 192000, 192000, 2, 16, 4, 6144, 24576};
constexpr PhysicalFormat mat{0x6d74632b, 0x4c, 768000, 768000, 768000, 2, 16, 4, 15360, 61440};

void format_identity() {
    CHECK(classify(ac3).kind == "ac3_iec60958");
    CHECK(classify(ac3).experimental_candidate == "ac3_48k");
    auto format = eac3;
    for (auto id : {0x63632b33u, 0x63642b33u, 0x63656333u}) {
        format.id = id;
        CHECK(classify(format).kind == "undocumented");
        CHECK(classify(format).experimental_candidate == "eac3_192k");
    }
    format = mat;
    for (auto id : {0x6d74632bu, 0x6d746374u}) {
        format.id = id;
        CHECK(classify(format).kind == "undocumented");
        CHECK(classify(format).experimental_candidate == "mat_768k");
    }
    // A codec ID or a coincident packet shape cannot identify a carrier.
    for (auto row : {ac3, eac3, mat}) {
        row.id = fourcc("lpcm");
        CHECK(classify(row).kind == "linear_pcm" && classify(row).experimental_candidate.empty());
        row.id = fourcc("ac-3");
        CHECK(classify(row).kind == "ac3" && classify(row).experimental_candidate.empty());
        row.id = fourcc("ec-3");
        CHECK(classify(row).kind == "eac3" && classify(row).experimental_candidate.empty());
        row.id = fourcc("mtc?");
        CHECK(classify(row).kind == "other" && classify(row).experimental_candidate.empty());
        row.id = row.rate == 48000 ? eac3.id : ac3.id;
        CHECK(classify(row).experimental_candidate.empty());
    }
}

void descriptor_mismatches() {
    for (auto field : {&PhysicalFormat::flags, &PhysicalFormat::channels, &PhysicalFormat::bits_per_channel,
                       &PhysicalFormat::bytes_per_frame, &PhysicalFormat::frames_per_packet,
                       &PhysicalFormat::bytes_per_packet}) {
        auto format = eac3;
        ++(format.*field);
        CHECK(classify(format).experimental_candidate.empty());
    }
    const PhysicalFormat same_throughput{mat.id, mat.flags, 192000, 192000, 192000, 8, 16, 16, 3840, 61440};
    CHECK(classify(same_throughput).experimental_candidate.empty());
}

void rate_selection() {
    auto format = eac3;
    format.rate = format.min_rate = format.max_rate = 176400;
    CHECK(classify(format).experimental_candidate.empty());
    format.max_rate = 192000;
    CHECK(classify(format).experimental_candidate.empty());
    format.rate = 0;
    CHECK(classify(format).experimental_candidate == "eac3_192k");
    format.max_rate = 191999;
    CHECK(classify(format).experimental_candidate.empty());
    format.max_rate = 384000;
    CHECK(classify(format).experimental_candidate == "eac3_192k");
    format.min_rate = 192001;
    CHECK(classify(format).experimental_candidate.empty());
    format.min_rate = 192000;
    CHECK(classify(format).experimental_candidate == "eac3_192k");
    format.max_rate = std::numeric_limits<double>::infinity();
    CHECK(classify(format).experimental_candidate.empty());
}
} // namespace

int main() try {
    format_identity();
    descriptor_mismatches();
    rate_selection();
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

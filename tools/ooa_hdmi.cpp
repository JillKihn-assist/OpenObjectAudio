// SPDX-License-Identifier: Apache-2.0
#include "../src/platform/wasapi_format.hpp"
#include "../src/hdmi_edid.hpp"
#ifdef __APPLE__
#include "../src/platform/hdmi_formats.hpp"
#elif defined(_WIN32)
#include "../src/platform/wasapi_probe.hpp"
#endif

#include <charconv>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string_view>

namespace {
using ooa::iec::Inspection;

std::string_view label(const Inspection& input) {
    using ooa::iec::Format;
    switch (input.format) {
    case Format::ac3: return "ac3";
    case Format::eac3: return "eac3";
    case Format::dts_core: return "dts";
    case Format::dts_hd: return input.channels == 2 ? "dts-hd-2ch" : "dts-hd";
    case Format::dts_uhd: return "dts-uhd";
    case Format::truehd_mat: return "truehd";
    }
    return "unknown";
}

void write_input(const Inspection& input) {
    std::cout << R"(,"input":{"format":)" << std::quoted(label(input))
              << R"(,"periods":)" << input.periods << R"(,"bytes":)" << input.bytes
              << R"(,"access_units":)" << input.access_units
              << R"(,"carrier_rate_hz":)" << input.rate_hz << R"(,"carrier_channels":)" << input.channels
              << R"(,"carrier_frames":)" << input.carrier_frames()
              << R"(,"min_carrier_frames":)" << input.min_frames << R"(,"max_carrier_frames":)" << input.max_frames
              << R"(,"source_rate_hz":)";
    if (input.source_rate_hz) std::cout << input.source_rate_hz;
    else std::cout << "null";
    std::cout << R"(,"source_channels":)";
    if (input.source_channels) std::cout << input.source_channels;
    else std::cout << "null";
    if (input.format == ooa::iec::Format::dts_uhd)
        std::cout << R"(,"bursts_per_au":)" << input.bursts_per_au << R"(,"delay_factor":)" << input.delay_factor;
    if (input.uhd_fefe) std::cout << R"(,"uhd_payload":"fefe")";
#ifdef __APPLE__
    std::cout << R"(,"two_word_packet":)";
    if (const auto view = ooa::hdmi::packet_view(input)) {
        std::cout << R"({"rate_hz":)" << view->rate_hz << R"(,"frames":)" << view->frames
                  << R"(,"bytes":)" << view->frames * 4 << '}';
    } else {
        std::cout << "null";
    }
#endif
    std::cout << '}';
}

void write_edid(const ooa::hdmi::EdidAudio& edid, const Inspection* input) {
    using ooa::hdmi::sad_rates;
    std::cout << std::boolalpha << R"(,"edid":{"extensions":)" << edid.extensions
              << R"(,"cta_blocks":)" << edid.cta_blocks << R"(,"displayid_cta_blocks":)" << edid.displayid_cta_blocks
              << R"(,"basic_audio":)" << edid.basic_audio
              << R"(,"dolby_mat_pcm_48khz_only":)";
    if (edid.dolby_mat_pcm_48_only) std::cout << *edid.dolby_mat_pcm_48_only;
    else std::cout << "null";
    std::cout << R"(,"descriptors":[)";
    bool first = true;
    for (const auto& sad : edid.descriptors) {
        if (!first) std::cout << ',';
        first = false;
        std::cout << R"({"block":)" << sad.block << R"(,"format":)" << std::quoted(sad.name())
                  << R"(,"max_channels":)" << sad.channels << R"(,"rates_hz":[)";
        bool first_rate = true;
        for (unsigned i = 0; i < sad_rates.size(); ++i) {
            if (!(sad.rates & (1u << i))) continue;
            if (!first_rate) std::cout << ',';
            first_rate = false;
            std::cout << sad_rates[i];
        }
        std::cout << R"(],"byte3":)" << sad.details;
        if (sad.code == 12) {
            const bool pcm = sad.details & 1;
            std::cout << R"(,"truehd":)" << !edid.dolby_mat_pcm_48_only.value_or(false)
                      << R"(,"object_and_channel_pcm":)" << pcm << R"(,"pcm_hash_required":)";
            if (pcm) std::cout << !(sad.details & 2);
            else std::cout << "null";
        } else if (sad.code == 10) {
            std::cout << R"(,"joc":)" << bool(sad.details & 1)
                      << R"(,"joc_acmod28":)" << bool(sad.details & 2);
        }
        std::cout << '}';
    }
    std::cout << "]}";
    if (input) std::cout << R"(,"sad_match":)" << std::quoted(edid.compare(*input));
}

std::uint32_t number(std::string_view text) {
    std::uint32_t value{};
    const bool hex = text.starts_with("0x") || text.starts_with("0X");
    if (hex) text.remove_prefix(2);
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, hex ? 16 : 10);
    if (parsed.ec != std::errc{} || parsed.ptr != end)
        throw std::invalid_argument("expected an unsigned decimal or hexadecimal integer");
    return value;
}

constexpr const char* usage =
    "ooa hdmi --inspect INPUT.iec\n"
    "ooa hdmi --edid DISPLAY.bin [INPUT.iec]\n"
    "ooa hdmi --wasapi-format INPUT.iec CONTENT_HZ SPEAKER_MASK [CONTENT_BYTES_PER_SEC] [--eac3-atmos | --mat-version VERSION]\n"
    "These commands run offline. The speaker mask describes the requested decoded programme.\n"
    "E-AC-3 defaults to DD+. Use --eac3-atmos to request the DD+ Atmos GUID without testing for JOC.\n"
    "For TrueHD only, request WASAPI MAT 1.0 (default), 2.0 or 2.1. The payload stays TrueHD.\n"
#ifdef __APPLE__
    "ooa hdmi [--check INPUT.iec]   Query Core Audio formats on HDMI and DisplayPort streams.\n"
#elif defined(_WIN32)
    "ooa hdmi --check INPUT.iec CONTENT_HZ SPEAKER_MASK [CONTENT_BYTES_PER_SEC] [--eac3-atmos | --mat-version VERSION]\n"
    "Query exclusive WASAPI format support on active render endpoints.\n"
#endif
    ;
} // namespace

int ooa_hdmi_main(int argc, char** argv) try {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    const bool inspect = mode == "--inspect" && argc == 3;
    const bool edid = mode == "--edid" && (argc == 3 || argc == 4);
    const bool query = mode == "--check";
    bool wasapi = mode == "--wasapi-format";
    bool core_audio = false;
#ifdef _WIN32
    wasapi |= query;
#elif defined(__APPLE__)
    core_audio = argc == 1 || (query && argc == 3);
#endif
    std::string_view mat_version;
    const bool eac3_atmos = wasapi && argc >= 6 && std::string_view(argv[argc - 1]) == "--eac3-atmos";
    if (eac3_atmos) {
        --argc;
    } else if (wasapi && argc >= 7 && std::string_view(argv[argc - 2]) == "--mat-version") {
        mat_version = argv[argc - 1];
        if (mat_version.empty()) throw std::invalid_argument("expected a MAT version");
        argc -= 2;
    }
    if (!(core_audio || inspect || edid || (wasapi && (argc == 5 || argc == 6)))) {
        const bool help = mode == "--help" && argc == 2;
        (help ? std::cout : std::cerr) << usage;
        return help ? 0 : 2;
    }
    ooa::hdmi::EdidAudio audio;
    if (edid) {
        std::ifstream file(argv[2], std::ios::binary);
        if (!file) throw std::runtime_error("Cannot open EDID file");
        audio = ooa::hdmi::read_edid(file);
    }
    Inspection input;
    const bool have_input = edid ? argc == 4 : argc > 1;
    if (have_input) {
        std::ifstream file(argv[edid ? 3 : 2], std::ios::binary);
        if (!file) throw std::runtime_error("Cannot open IEC file");
        input = ooa::iec::inspect_bursts(file);
        if (!input.error.empty()) {
            std::cerr << "IEC check failed after " << input.bytes << " verified bytes: " << input.error << '\n';
            return 1;
        }
    }
    const ooa::wasapi::Content content = wasapi
        ? ooa::wasapi::Content{number(argv[3]), number(argv[4]), argc == 6 ? number(argv[5]) : 0, mat_version, eac3_atmos}
        : ooa::wasapi::Content{};
    const auto descriptor = wasapi ? ooa::wasapi::describe(input, content) : std::array<std::uint8_t, 52>{};
    const char* schema = inspect ? "ooa.iec.v1" : edid ? "ooa.edid.v1" : wasapi ? "ooa.wasapi.v1" :
                         query ? "ooa.hdmi.v2" : "ooa.hdmi.v1";
    std::cout << R"({"schema":")" << schema << R"(","passthrough":"untested")";
    if (have_input) write_input(input);
    if (edid) write_edid(audio, have_input ? &input : nullptr);
    int status{};
    if (wasapi) {
        std::cout << R"(,"requested":{"content_rate_hz":)" << content.rate
                  << R"(,"speaker_mask":)" << content.mask
                  << R"(,"content_channels":)" << std::popcount(content.mask)
                  << R"(,"content_bytes_per_sec":)" << content.average_bytes_per_sec;
        if (input.format == ooa::iec::Format::truehd_mat)
            std::cout << R"(,"mat_version":)" << std::quoted(mat_version.empty() ? "1.0" : mat_version);
        if (input.format == ooa::iec::Format::eac3)
            std::cout << R"(,"eac3_subformat":)" << std::quoted(eac3_atmos ? "ddplus_atmos" : "ddplus");
        std::cout << R"(,"wave_format_hex":")";
        constexpr char digits[] = "0123456789abcdef";
        for (auto byte : descriptor) std::cout << digits[byte >> 4] << digits[byte & 15];
        std::cout << "\"}";
    }
#ifdef __APPLE__
    if (core_audio) status = ooa::hdmi::report_devices(query ? &input : nullptr);
#elif defined(_WIN32)
    if (query) {
        std::cout << R"(,"endpoints":)";
        status = ooa::wasapi::report_endpoints(descriptor);
    }
#endif
    std::cout << "}\n" << std::flush;
    return std::cout ? status : 1;
} catch (const std::invalid_argument& error) {
    std::cerr << error.what() << '\n';
    return 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}

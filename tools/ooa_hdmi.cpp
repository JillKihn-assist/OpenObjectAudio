// SPDX-License-Identifier: Apache-2.0
#include "../src/platform/hdmi_formats.hpp"

#include <CoreAudio/CoreAudio.h>

#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string_view>
#include <vector>

namespace {
using namespace ooa::hdmi;

static_assert(fourcc("lpcm") == kAudioFormatLinearPCM && fourcc("ac-3") == kAudioFormatAC3 &&
              fourcc("cac3") == kAudioFormat60958AC3 && fourcc("ec-3") == kAudioFormatEnhancedAC3);

struct Error {
    AudioObjectID object;
    AudioObjectPropertySelector selector;
    OSStatus status;
};

struct Probe {
    std::vector<Error> errors;

    bool check(AudioObjectID object, AudioObjectPropertySelector selector, OSStatus status, bool valid_size) {
        if (status == noErr && !valid_size) status = kAudioHardwareBadPropertySizeError;
        if (status == noErr) return true;
        errors.push_back({object, selector, status});
        return false;
    }

    UInt32 value(AudioDeviceID device, AudioObjectPropertySelector selector) {
        const AudioObjectPropertyAddress address{selector, kAudioObjectPropertyScopeGlobal,
                                                 kAudioObjectPropertyElementMain};
        UInt32 result{}, size = sizeof(result);
        const auto status = AudioObjectGetPropertyData(device, &address, 0, nullptr, &size, &result);
        return check(device, selector, status, size == sizeof(result)) ? result : 0;
    }

    template<class T>
    std::vector<T> list(AudioObjectID object, AudioObjectPropertySelector selector,
                        AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
        const AudioObjectPropertyAddress address{selector, scope, kAudioObjectPropertyElementMain};
        UInt32 size{};
        auto status = AudioObjectGetPropertyDataSize(object, &address, 0, nullptr, &size);
        if (!check(object, selector, status, size % sizeof(T) == 0) || size == 0) return {};
        std::vector<T> data(size / sizeof(T));
        // A display can disappear between the size and data queries.
        UInt32 used = size;
        status = AudioObjectGetPropertyData(object, &address, 0, nullptr, &used, data.data());
        if (!check(object, selector, status, used <= size && used % sizeof(T) == 0)) return {};
        data.resize(used / sizeof(T));
        return data;
    }
};

void write_fourcc(UInt32 code) {
    char text[4];
    for (unsigned i = 0; i < 4; ++i) {
        const auto byte = (code >> (24 - 8 * i)) & 0xff;
        if (byte < 0x20 || byte > 0x7e) {
            std::cout << "null";
            return;
        }
        text[i] = static_cast<char>(byte);
    }
    std::cout << std::quoted(std::string_view(text, 4));
}

void write_rate(double rate) {
    if (std::isfinite(rate)) std::cout << rate;
    else std::cout << "null";
}

void write_format(const AudioStreamRangedDescription& item) {
    const auto& f = item.mFormat;
    const auto& range = item.mSampleRateRange;
    const auto match = classify({f.mFormatID, f.mFormatFlags, f.mSampleRate, range.mMinimum, range.mMaximum,
                                 f.mChannelsPerFrame, f.mBitsPerChannel, f.mBytesPerFrame,
                                 f.mFramesPerPacket, f.mBytesPerPacket});
    std::cout << R"({"format_id":)" << f.mFormatID << R"(,"fourcc":)";
    write_fourcc(f.mFormatID);
    std::cout << R"(,"flags":)" << f.mFormatFlags << R"(,"sample_rate":)";
    write_rate(f.mSampleRate);
    std::cout << R"(,"min_rate":)";
    write_rate(range.mMinimum);
    std::cout << R"(,"max_rate":)";
    write_rate(range.mMaximum);
    std::cout << R"(,"channels_per_frame":)" << f.mChannelsPerFrame
              << R"(,"bits_per_channel":)" << f.mBitsPerChannel
              << R"(,"bytes_per_frame":)" << f.mBytesPerFrame
              << R"(,"frames_per_packet":)" << f.mFramesPerPacket
              << R"(,"bytes_per_packet":)" << f.mBytesPerPacket
              << R"(,"kind":)" << std::quoted(match.kind)
              << R"(,"experimental_candidate":)";
    if (match.experimental_candidate.empty()) std::cout << "null";
    else std::cout << std::quoted(match.experimental_candidate);
    std::cout << '}';
}

int report() {
    Probe probe;
    std::cout << std::setprecision(std::numeric_limits<double>::max_digits10)
              << R"({"schema":"ooa.hdmi.v1","passthrough":"untested","devices":[)";
    bool first = true;
    for (auto device : probe.list<AudioDeviceID>(kAudioObjectSystemObject, kAudioHardwarePropertyDevices)) {
        const auto type = probe.value(device, kAudioDevicePropertyTransportType);
        if (type != kAudioDeviceTransportTypeHDMI && type != kAudioDeviceTransportTypeDisplayPort) continue;
        if (!probe.value(device, kAudioDevicePropertyDeviceIsAlive)) continue;
        const auto streams = probe.list<AudioStreamID>(device, kAudioDevicePropertyStreams,
                                                       kAudioObjectPropertyScopeOutput);
        if (streams.empty()) continue;
        if (!first) std::cout << ',';
        first = false;
        std::cout << R"({"device_id":)" << device << R"(,"transport":")"
                  << (type == kAudioDeviceTransportTypeHDMI ? "hdmi" : "displayport")
                  << R"(","streams":[)";
        for (std::size_t i = 0; i < streams.size(); ++i) {
            if (i) std::cout << ',';
            std::cout << R"({"stream_id":)" << streams[i] << R"(,"physical_formats":[)";
            const auto formats = probe.list<AudioStreamRangedDescription>(
                streams[i], kAudioStreamPropertyAvailablePhysicalFormats);
            for (std::size_t j = 0; j < formats.size(); ++j) {
                if (j) std::cout << ',';
                write_format(formats[j]);
            }
            std::cout << "]}";
        }
        std::cout << "]}";
    }
    std::cout << R"(],"errors":[)";
    for (std::size_t i = 0; i < probe.errors.size(); ++i) {
        const auto& error = probe.errors[i];
        if (i) std::cout << ',';
        std::cout << R"({"object_id":)" << error.object << R"(,"selector":)";
        write_fourcc(error.selector);
        std::cout << R"(,"os_status":)" << error.status << '}';
    }
    std::cout << "]}\n" << std::flush;
    return probe.errors.empty() && std::cout ? 0 : 1;
}
} // namespace

int main(int argc, char** argv) {
    if (argc == 1) return report();
    const bool help = argc == 2 && std::string_view(argv[1]) == "--help";
    (help ? std::cout : std::cerr)
        << "Usage: ooa_hdmi\nList available Core Audio HDMI and DisplayPort output formats as JSON.\n";
    return help ? 0 : 2;
}

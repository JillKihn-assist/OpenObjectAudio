// SPDX-License-Identifier: Apache-2.0
#include "hdmi_formats.hpp"

#include <CoreAudio/CoreAudio.h>

#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

namespace {
using namespace ooa::hdmi;
using ooa::iec::Inspection;

static_assert(fourcc("lpcm") == kAudioFormatLinearPCM && fourcc("ac-3") == kAudioFormatAC3 &&
              fourcc("cac3") == kAudioFormat60958AC3 && fourcc("ec-3") == kAudioFormatEnhancedAC3);
static_assert((kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked |
               kAudioFormatFlagIsNonMixable) == 0x4c);

struct Error {
    AudioObjectID object;
    AudioObjectPropertySelector selector;
    OSStatus status;
};

StreamFormat describe(const AudioStreamBasicDescription& f, AudioValueRange range) {
    return {f.mFormatID, f.mFormatFlags, f.mSampleRate, range.mMinimum, range.mMaximum,
            f.mChannelsPerFrame, f.mBitsPerChannel, f.mBytesPerFrame,
            f.mFramesPerPacket, f.mBytesPerPacket};
}

struct Probe {
    std::vector<Error> errors;

    bool check(AudioObjectID object, AudioObjectPropertySelector selector, OSStatus status, bool valid_size) {
        if (status == noErr && !valid_size) status = kAudioHardwareBadPropertySizeError;
        if (status == noErr) return true;
        errors.push_back({object, selector, status});
        return false;
    }

    template<class T>
    std::optional<T> value(AudioObjectID object, AudioObjectPropertySelector selector,
                           AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal) {
        const AudioObjectPropertyAddress address{selector, scope, kAudioObjectPropertyElementMain};
        T result{};
        UInt32 size = sizeof(result);
        const auto status = AudioObjectGetPropertyData(object, &address, 0, nullptr, &size, &result);
        if (!check(object, selector, status, size == sizeof(result))) return {};
        return result;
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

    std::vector<StreamFormat> available(AudioStreamID stream, AudioObjectPropertySelector selector) {
        std::vector<StreamFormat> formats;
        for (const auto& item : list<AudioStreamRangedDescription>(stream, selector))
            formats.push_back(describe(item.mFormat, item.mSampleRateRange));
        return formats;
    }

    std::optional<StreamFormat> current(AudioStreamID stream, AudioObjectPropertySelector selector) {
        const auto f = value<AudioStreamBasicDescription>(stream, selector);
        if (!f) return {};
        return describe(*f, {f->mSampleRate, f->mSampleRate});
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

std::string_view label(Evidence evidence) {
    switch (evidence) {
    case Evidence::documented: return "documented";
    case Evidence::experimental: return "experimental";
    case Evidence::pcm_only: return "pcm_only";
    case Evidence::no_match: return "no_match";
    case Evidence::unknown: return "unknown";
    }
}

void write_format(const StreamFormat& f, const Inspection* input) {
    const auto description = classify(f);
    std::cout << R"({"format_id":)" << f.id << R"(,"fourcc":)";
    write_fourcc(f.id);
    std::cout << R"(,"flags":)" << f.flags << R"(,"sample_rate":)";
    write_rate(f.rate);
    std::cout << R"(,"min_rate":)";
    write_rate(f.min_rate);
    std::cout << R"(,"max_rate":)";
    write_rate(f.max_rate);
    std::cout << R"(,"channels_per_frame":)" << f.channels
              << R"(,"bits_per_channel":)" << f.bits_per_channel
              << R"(,"bytes_per_frame":)" << f.bytes_per_frame
              << R"(,"frames_per_packet":)" << f.frames_per_packet
              << R"(,"bytes_per_packet":)" << f.bytes_per_packet
              << R"(,"kind":)" << std::quoted(description.kind)
              << R"(,"experimental_candidate":)";
    if (description.experimental_candidate.empty()) std::cout << "null";
    else std::cout << std::quoted(description.experimental_candidate);
    if (input) std::cout << R"(,"match":)" << std::quoted(label(match(*input, f)));
    std::cout << '}';
}

void write_formats(std::span<const StreamFormat> formats, const Inspection* input) {
    std::cout << '[';
    for (std::size_t i = 0; i < formats.size(); ++i) {
        if (i) std::cout << ',';
        write_format(formats[i], input);
    }
    std::cout << ']';
}

void write_frames(std::optional<std::uint64_t> frames) {
    if (frames) std::cout << *frames;
    else std::cout << "null";
}

struct DeviceTiming {
    std::optional<UInt32> max_frames, latency;
};

DeviceTiming write_timing(Probe& probe, AudioDeviceID device) {
    const auto minimum = probe.value<UInt32>(device, kAudioDevicePropertyBufferFrameSize);
    // The variable-size selector is optional. When present its UInt32 value
    // is the largest buffer size, and BufferFrameSize is the smallest.
    const AudioObjectPropertyAddress variable{kAudioDevicePropertyUsesVariableBufferFrameSizes,
                                              kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    const auto maximum = AudioObjectHasProperty(device, &variable)
        ? probe.value<UInt32>(device, variable.mSelector) : minimum;
    const auto latency = probe.value<UInt32>(device, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
    const auto rate = probe.value<Float64>(device, kAudioDevicePropertyNominalSampleRate);
    std::cout << R"(,"nominal_rate_hz":)";
    if (rate) write_rate(*rate);
    else std::cout << "null";
    std::cout << R"(,"io_buffer_min_frames":)";
    write_frames(minimum);
    std::cout << R"(,"io_buffer_max_frames":)";
    write_frames(maximum);
    std::cout << R"(,"output_latency_frames":)";
    write_frames(latency);
    return {maximum, latency};
}

void write_stream(Probe& probe, AudioStreamID stream, const Inspection* input, const DeviceTiming& timing) {
    const auto physical = probe.available(stream, kAudioStreamPropertyAvailablePhysicalFormats);
    std::cout << R"({"stream_id":)" << stream << R"(,"physical_formats":)";
    write_formats(physical, input);
    if (input) {
        const auto io = probe.available(stream, kAudioStreamPropertyAvailableVirtualFormats);
        const auto p = probe.current(stream, kAudioStreamPropertyPhysicalFormat);
        const auto v = probe.current(stream, kAudioStreamPropertyVirtualFormat);
        const auto current = p && v ? route(*input, {&*p, 1}, {&*v, 1}) : Evidence::unknown;
        const auto active = probe.value<UInt32>(stream, kAudioStreamPropertyIsActive);
        const auto latency = probe.value<UInt32>(stream, kAudioStreamPropertyLatency);
        std::cout << R"(,"virtual_formats":)";
        write_formats(io, input);
        std::cout << R"(,"current_physical_format":)";
        if (p) write_format(*p, input);
        else std::cout << "null";
        std::cout << R"(,"current_virtual_format":)";
        if (v) write_format(*v, input);
        else std::cout << "null";
        std::cout << R"(,"available_route":)" << std::quoted(label(route(*input, physical, io)))
                  << R"(,"current_route":)" << std::quoted(label(current))
                  << R"(,"io_enabled":)" << (active ? *active ? "true" : "false" : "null")
                  << R"(,"stream_latency_frames":)";
        write_frames(latency);
        std::cout << R"(,"device_and_stream_latency_frames":)";
        if (latency && timing.latency) std::cout << std::uint64_t{*timing.latency} + *latency;
        else std::cout << "null";
        std::cout << R"(,"max_queue_read_bytes":)";
        if (active.value_or(0) && timing.max_frames &&
            (current == Evidence::documented || current == Evidence::experimental)) {
            std::cout << queue_read_bytes(*input, std::uint64_t{*timing.max_frames} * v->bytes_per_frame);
        } else std::cout << "null";
    }
    std::cout << '}';
}

} // namespace

int ooa::hdmi::report_devices(const iec::Inspection* input) {
    Probe probe;
    std::cout << std::setprecision(std::numeric_limits<double>::max_digits10)
              << R"(,"devices":[)";
    bool first = true;
    for (auto device : probe.list<AudioDeviceID>(kAudioObjectSystemObject, kAudioHardwarePropertyDevices)) {
        const auto type = probe.value<UInt32>(device, kAudioDevicePropertyTransportType);
        if (type != kAudioDeviceTransportTypeHDMI && type != kAudioDeviceTransportTypeDisplayPort) continue;
        if (!probe.value<UInt32>(device, kAudioDevicePropertyDeviceIsAlive).value_or(0)) continue;
        const auto streams = probe.list<AudioStreamID>(device, kAudioDevicePropertyStreams,
                                                       kAudioObjectPropertyScopeOutput);
        if (streams.empty()) continue;
        if (!first) std::cout << ',';
        first = false;
        std::cout << R"({"device_id":)" << device << R"(,"transport":")"
                  << (type == kAudioDeviceTransportTypeHDMI ? "hdmi" : "displayport") << '"';
        const auto timing = input ? write_timing(probe, device) : DeviceTiming{};
        std::cout << R"(,"streams":[)";
        for (std::size_t i = 0; i < streams.size(); ++i) {
            if (i) std::cout << ',';
            write_stream(probe, streams[i], input, timing);
        }
        std::cout << "]}";
    }
    std::cout << R"(],"errors":[)";
    for (std::size_t i = 0; i < probe.errors.size(); ++i) {
        if (i) std::cout << ',';
        const auto& error = probe.errors[i];
        std::cout << R"({"object_id":)" << error.object << R"(,"selector":)";
        write_fourcc(error.selector);
        std::cout << R"(,"os_status":)" << error.status << '}';
    }
    std::cout << ']';
    return probe.errors.empty() && std::cout ? 0 : 1;
}

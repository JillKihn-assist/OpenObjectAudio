// SPDX-License-Identifier: Apache-2.0
// This executable links against the transport ABI only. The declarations
// come from Apple's SDK, and every HAL entry used by the adapter is defined
// below. Any new HAL dependency requires a matching test double to link.
#include <ooa/coreaudio_ac3.hpp>
#include "fixtures/ffmpeg/mono_frame.hpp"

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>

namespace {
using ooa::hdmi::CoreAudioAc3;
using State = CoreAudioAc3::State;
using Bytes = std::vector<std::uint8_t>;

void check(bool ok, const char* expr, int line) {
    if (ok) return;
    std::cerr << line << ": " << expr << '\n';
    std::abort();
}
#define CHECK(expr) check((expr), #expr, __LINE__)

constexpr AudioDeviceID device = 111;
constexpr AudioStreamID stream = 333;
struct {
    AudioDeviceIOBlock cycle{};
    AudioObjectPropertyListenerBlock changed{};
    UInt32 inputs{}, outputs{1}, type{kAudioDeviceTransportTypeHDMI};
    AudioStreamID selected{stream};
    pid_t owner{getpid()};
    AudioFormatID format{kAudioFormat60958AC3};
    unsigned listeners{}, stops{}, starts{}, destroys{}, fail_listener{};
    OSStatus start_error{}, stop_error{}, destroy_error{}, remove_error{};
} hal;
} // namespace

OSStatus AudioObjectGetPropertyDataSize(AudioObjectID id, const AudioObjectPropertyAddress* p,
                                        UInt32, const void*, UInt32* size) {
    CHECK(id == device && p->mSelector == kAudioDevicePropertyStreams);
    *size = (p->mScope == kAudioObjectPropertyScopeOutput ? hal.outputs : hal.inputs) * sizeof(AudioStreamID);
    return noErr;
}

OSStatus AudioObjectGetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress* p,
                                    UInt32, const void*, UInt32* size, void* data) {
    CHECK(id == device || id == stream);
    const auto put = [&](auto value) {
        CHECK(*size == sizeof(value));
        std::memcpy(data, &value, *size);
        return noErr;
    };
    switch (p->mSelector) {
    case kAudioDevicePropertyTransportType: return put(hal.type);
    case kAudioDevicePropertyHogMode: return put(hal.owner);
    case kAudioDevicePropertyStreams: return put(hal.selected);
    case kAudioDevicePropertyNominalSampleRate: return put(48000.0);
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioStreamPropertyIsActive: return put(UInt32{1});
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyVirtualFormat: {
        const auto format = p->mSelector == kAudioStreamPropertyVirtualFormat ? hal.format : kAudioFormat60958AC3;
        return put(AudioStreamBasicDescription{48000.0, format, 0x4c, 6144, 1536, 4, 2, 16, 0});
    }
    default: std::abort();
    }
}

OSStatus AudioObjectAddPropertyListenerBlock(AudioObjectID, const AudioObjectPropertyAddress* p,
                                             dispatch_queue_t, AudioObjectPropertyListenerBlock listener) {
    if (hal.listeners + 1 == hal.fail_listener) return -99;
    ++hal.listeners;
    if (p->mSelector == kAudioStreamPropertyVirtualFormat) hal.changed = Block_copy(listener);
    return noErr;
}

OSStatus AudioObjectRemovePropertyListenerBlock(AudioObjectID, const AudioObjectPropertyAddress* p,
                                                dispatch_queue_t, AudioObjectPropertyListenerBlock listener) {
    if (p->mSelector == kAudioStreamPropertyVirtualFormat) {
        CHECK(hal.changed == listener);
        if (hal.remove_error) return hal.remove_error;
        Block_release(hal.changed);
        hal.changed = nullptr;
    }
    --hal.listeners;
    return noErr;
}

OSStatus AudioDeviceCreateIOProcIDWithBlock(AudioDeviceIOProcID* proc, AudioObjectID id, dispatch_queue_t,
                                            AudioDeviceIOBlock callback) {
    CHECK(id == device && !hal.cycle);
    hal.cycle = Block_copy(callback);
    *proc = reinterpret_cast<AudioDeviceIOProcID>(1); // Opaque token for block registration.
    return noErr;
}

OSStatus AudioDeviceStart(AudioObjectID id, AudioDeviceIOProcID proc) {
    CHECK(id == device && proc);
    ++hal.starts;
    return hal.start_error;
}

OSStatus AudioDeviceStop(AudioObjectID id, AudioDeviceIOProcID proc) {
    CHECK(id == device && proc);
    ++hal.stops;
    return hal.stop_error;
}

OSStatus AudioDeviceDestroyIOProcID(AudioObjectID id, AudioDeviceIOProcID proc) {
    CHECK(id == device && proc && hal.cycle);
    ++hal.destroys;
    if (hal.destroy_error) return hal.destroy_error;
    Block_release(hal.cycle);
    hal.cycle = nullptr;
    return noErr;
}

int main() {
    CoreAudioAc3 sink;
    ooa_transport_api_v1 api{};
    ooa_transport* handle{};
    CHECK(ooa_transport_get_api(1, 1, sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 1) == OOA_TRANSPORT_OK);
    auto unit = eac3_fixture::ac3_mono();
    Bytes expected;
    const auto start = [&] {
        CHECK(!hal.listeners && !hal.changed && !hal.cycle);
        ooa_transport_result r{};
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
        CHECK(api.push(handle, unit.data(), static_cast<UInt32>(unit.size()), &r) == OOA_TRANSPORT_OK);
        expected.assign(r.bursts[0].bytes, r.bursts[0].bytes + r.bursts[0].byte_count);
        CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK);
        return sink.start(device, stream, handle);
    };

    CHECK(sink.start(device, stream, handle).state == State::invalid_source);
    hal.inputs = 1;
    CHECK(start().state == State::unavailable);
    hal.inputs = 0;
    hal.outputs = 2;
    CHECK(start().state == State::unavailable);
    hal.outputs = 1;
    hal.type = kAudioDeviceTransportTypeUSB;
    CHECK(start().state == State::unavailable);
    hal.type = kAudioDeviceTransportTypeDisplayPort;
    hal.owner = -1;
    CHECK(start().state == State::unavailable);
    hal.owner = getpid();
    hal.selected = stream + 1;
    CHECK(start().state == State::unavailable);
    hal.selected = stream;
    hal.format = kAudioFormatLinearPCM;
    CHECK(start().state == State::unavailable);
    hal.format = kAudioFormat60958AC3;
    hal.fail_listener = 5;
    CHECK(start().os_status == -99 && !hal.starts);
    hal.fail_listener = 0;
    hal.start_error = -2;
    CHECK(start().os_status == -2 && hal.starts == 1 && hal.destroys == 1 && !hal.stops);
    hal.start_error = noErr;

    CHECK(start().state == State::running && hal.changed && hal.cycle);
    CHECK(sink.start(device, stream, handle).state == State::busy);
    const auto old_cycle = Block_copy(hal.cycle);
    const auto old_change = Block_copy(hal.changed);
    AudioTimeStamp now{}, out{};
    now.mFlags = out.mFlags = kAudioTimeStampSampleTimeValid;
    Bytes block(512 * 4);
    AudioBufferList input{}, buffers{1, {{2, static_cast<UInt32>(block.size()), block.data()}}};
    const auto cycle = [&](unsigned n, AudioDeviceIOBlock callback) {
        now.mSampleTime = n * 512;
        out.mSampleTime = now.mSampleTime + 128;
        std::fill(block.begin(), block.end(), 0);
        callback(&now, &input, &now, &buffers, &out);
        CHECK(buffers.mBuffers[0].mDataByteSize == block.size());
    };
    cycle(0, hal.cycle);
    CHECK(!std::memcmp(expected.data(), block.data(), block.size()) && sink.status().submitted_frames == 512);
    const AudioObjectPropertyAddress property{kAudioStreamPropertyVirtualFormat,
                                               kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    hal.changed(1, &property);
    cycle(1, hal.cycle);
    CHECK(block == Bytes(block.size()) && sink.status().state == State::interrupted);
    hal.stop_error = -42;
    CHECK(sink.stop().os_status == -42);
    hal.stop_error = noErr;

    // A copied callback or property notification can outlive its registration.
    hal.type = kAudioDeviceTransportTypeHDMI;
    CHECK(start().state == State::running);
    old_change(1, &property);
    cycle(1, old_cycle);
    CHECK(block == Bytes(block.size()) && sink.status().state == State::running);
    for (unsigned n = 0; n < 3; ++n) {
        cycle(n, hal.cycle);
        CHECK(!std::memcmp(expected.data() + n * block.size(), block.data(), block.size()));
    }
    cycle(3, hal.cycle);
    CHECK(sink.status().state == State::running);
    cycle(4, hal.cycle);
    CHECK(sink.status().state == State::drained);
    CHECK(sink.stop().submitted_frames == 1536 && !hal.listeners && !hal.cycle);
    CHECK(hal.starts == 3 && hal.stops == 2 && hal.destroys == 3);

    // A stopped IOProc and a listener can fail to unregister independently.
    CHECK(start().state == State::running);
    hal.destroy_error = -21;
    hal.remove_error = -22;
    CHECK(sink.stop().os_status == -21 && sink.status().cleanup_pending);
    CHECK(hal.cycle && hal.changed && hal.listeners == 1);
    cycle(0, hal.cycle);
    CHECK(block == Bytes(block.size()) && sink.status().submitted_frames == 0);
    CHECK(sink.start(device, stream, handle).state == State::busy);
    hal.destroy_error = noErr;
    CHECK(sink.stop().os_status == -22 && sink.status().cleanup_pending);
    CHECK(!hal.cycle && hal.changed && hal.listeners == 1 && hal.stops == 3);
    hal.remove_error = noErr;
    CHECK(!sink.stop().cleanup_pending && sink.status().os_status == noErr);
    CHECK(!hal.listeners && !hal.changed && hal.destroys == 5);

    // Failed setup also needs a way to retry incomplete cleanup.
    hal.start_error = -2;
    hal.destroy_error = -21;
    CHECK(start().cleanup_pending && sink.status().os_status == -2);
    CHECK(hal.cycle && !hal.listeners);
    hal.start_error = hal.destroy_error = noErr;
    CHECK(!sink.stop().cleanup_pending && !hal.cycle);
    CHECK(start().state == State::running && !sink.stop().cleanup_pending);
    api.destroy(handle);
    cycle(1, old_cycle);
    Block_release(old_cycle);
    Block_release(old_change);
}

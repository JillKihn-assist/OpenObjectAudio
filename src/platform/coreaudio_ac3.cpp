// SPDX-License-Identifier: Apache-2.0
#include <ooa/coreaudio_ac3.hpp>

#include "hdmi_ac3.hpp"

#include <Block.h>
#include <CoreAudio/CoreAudio.h>
#include <unistd.h>

namespace ooa::hdmi {
namespace {

static_assert(std::atomic<std::uint64_t>::is_always_lock_free &&
              std::atomic<CoreAudioAc3::State>::is_always_lock_free);
static_assert(kAudioFormat60958AC3 == fourcc("cac3"));

struct Property {
    AudioObjectID object;
    AudioObjectPropertyAddress address;

    Property(AudioObjectID id, AudioObjectPropertySelector selector,
             AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal)
        : object(id), address{selector, scope, kAudioObjectPropertyElementMain} {}
};

StreamFormat current(const AudioStreamBasicDescription& f) {
    return {f.mFormatID, f.mFormatFlags, f.mSampleRate, f.mSampleRate, f.mSampleRate,
            f.mChannelsPerFrame, f.mBitsPerChannel, f.mBytesPerFrame, f.mFramesPerPacket, f.mBytesPerPacket};
}

} // namespace

struct CoreAudioAc3::Run {
    AudioDeviceID device;
    AudioStreamID stream;
    std::shared_ptr<Ac3Delivery> output = std::make_shared<Ac3Delivery>();
    AudioDeviceIOProcID proc{};
    AudioObjectPropertyListenerBlock listener{};
    bool started{};
    OSStatus error{};

    const Property inputs{device, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput};
    const Property outputs{device, kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput};
    Property watch[12]{
        inputs, outputs, {device, kAudioDevicePropertyDeviceIsAlive},
        {device, kAudioDevicePropertyHogMode}, {device, kAudioDevicePropertyNominalSampleRate},
        {device, kAudioDevicePropertyDeviceHasChanged}, {device, kAudioDevicePropertyIOStoppedAbnormally},
        {device, kAudioDeviceProcessorOverload}, {stream, kAudioStreamPropertyIsActive},
        {stream, kAudioStreamPropertyPhysicalFormat}, {stream, kAudioStreamPropertyVirtualFormat},
        {kAudioObjectSystemObject, kAudioHardwarePropertyServiceRestarted}
    };
    std::size_t registered{};

    Run(AudioDeviceID device_id, AudioStreamID stream_id) : device(device_id), stream(stream_id) {}
    ~Run() { if (listener) Block_release(listener); }

    bool ok(OSStatus status) noexcept {
        if (status && !error) error = status;
        return status == noErr;
    }

    template<class T>
    bool get(Property p, T& value) noexcept {
        UInt32 size = sizeof(value);
        return ok(AudioObjectGetPropertyData(p.object, &p.address, 0, nullptr, &size, &value)) &&
               size == sizeof(value);
    }

    bool matches() noexcept {
        UInt32 type{}, alive{}, bytes{}, active{};
        pid_t owner{};
        AudioStreamID selected{};
        Float64 nominal{};
        AudioStreamBasicDescription physical{}, io{};
        // Limit the adapter to one dedicated output. Starting an IOProc on a
        // duplex device could also enable inputs or unrelated output streams.
        return get({device, kAudioDevicePropertyTransportType}, type) &&
               (type == kAudioDeviceTransportTypeHDMI || type == kAudioDeviceTransportTypeDisplayPort) &&
               get({device, kAudioDevicePropertyDeviceIsAlive}, alive) && alive &&
               get({device, kAudioDevicePropertyHogMode}, owner) && owner == getpid() &&
               ok(AudioObjectGetPropertyDataSize(device, &inputs.address, 0, nullptr, &bytes)) && !bytes &&
               ok(AudioObjectGetPropertyDataSize(device, &outputs.address, 0, nullptr, &bytes)) &&
               bytes == sizeof(selected) && get(outputs, selected) && selected == stream &&
               get({device, kAudioDevicePropertyNominalSampleRate}, nominal) &&
               get({stream, kAudioStreamPropertyIsActive}, active) && active &&
               get({stream, kAudioStreamPropertyPhysicalFormat}, physical) &&
               get({stream, kAudioStreamPropertyVirtualFormat}, io) &&
               output->accepts(nominal, current(physical), current(io));
    }

    bool begin() {
        // HAL copies the blocks. Each one retains only this run's delivery
        // state, so a late notification cannot cancel a replacement run.
        const auto delivery = output;
        listener = Block_copy(^(UInt32, const AudioObjectPropertyAddress*) { delivery->interrupt(); });
        for (const auto& p : watch) {
            if (!ok(AudioObjectAddPropertyListenerBlock(p.object, &p.address, nullptr, listener))) return false;
            ++registered;
        }
        if (!matches()) return false;
        const AudioDeviceIOBlock io = ^(const AudioTimeStamp* now, const AudioBufferList*,
                                         const AudioTimeStamp*, AudioBufferList* buffers,
                                         const AudioTimeStamp* time) noexcept
#if __has_cpp_attribute(clang::nonblocking)
                                         [[clang::nonblocking]]
#endif
        {
            if (buffers->mNumberBuffers != 1 || buffers->mBuffers[0].mNumberChannels != 2)
                return delivery->interrupt();
            if (!(now->mFlags & time->mFlags & kAudioTimeStampSampleTimeValid))
                return delivery->interrupt(State::discontinuity);
            const auto& b = buffers->mBuffers[0];
            delivery->render(b.mData, b.mDataByteSize, now->mSampleTime, time->mSampleTime);
        };
        if (!ok(AudioDeviceCreateIOProcIDWithBlock(&proc, device, nullptr, io)) ||
            output->status().state != State::running) return false;
        started = ok(AudioDeviceStart(device, proc));
        return started;
    }

    Status close() noexcept {
        output->stop();
        if (started && ok(AudioDeviceStop(device, proc))) started = false;
        if (proc && ok(AudioDeviceDestroyIOProcID(device, proc))) {
            proc = nullptr;
            started = false;
        }
        // Retain only registrations that still need a matching removal.
        std::size_t pending{};
        for (std::size_t i = 0; i < registered; ++i) {
            const auto& p = watch[i];
            if (!ok(AudioObjectRemovePropertyListenerBlock(p.object, &p.address, nullptr, listener)))
                watch[pending++] = p;
        }
        registered = pending;
        auto result = output->status();
        result.os_status = error;
        result.cleanup_pending = proc || registered;
        error = noErr;
        return result;
    }
};

CoreAudioAc3::CoreAudioAc3() = default;
CoreAudioAc3::~CoreAudioAc3() { (void)stop(); }

CoreAudioAc3::Status CoreAudioAc3::start(std::uint32_t device_id, std::uint32_t stream_id,
                                        ooa_transport* queue) {
    if (run_) {
        auto result = status();
        result.state = State::busy;
        return result;
    }
    run_ = std::make_unique<Run>(device_id, stream_id);
    if (!run_->output->prime(queue)) run_->output->interrupt(State::invalid_source);
    else if (run_->begin()) return status();
    else run_->output->interrupt(State::unavailable);
    return stop();
}

CoreAudioAc3::Status CoreAudioAc3::status() const noexcept {
    return run_ && !last_.cleanup_pending ? run_->output->status() : last_;
}

CoreAudioAc3::Status CoreAudioAc3::stop() noexcept {
    if (run_) {
        last_ = run_->close();
        if (!last_.cleanup_pending) run_.reset();
    }
    return last_;
}

} // namespace ooa::hdmi

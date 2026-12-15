#include "audio.hpp"

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <stdexcept>

namespace ps5::macos {
size_t PcmQueue::submit(std::span<const int16_t> pcm, unsigned channels, unsigned sample_rate) noexcept {
    if (sample_rate != rate || (channels != 1 && channels != 2) || pcm.size() % channels) return 0;
    const auto head = written_.load(std::memory_order_relaxed);
    const auto used = head - read_.load(std::memory_order_acquire);
    const auto frames = std::min<size_t>(pcm.size() / channels, capacity - used);
    for (size_t i = 0; i < frames; ++i) {
        const auto frame = (head + i) % capacity;
        samples_[2 * frame] = pcm[i * channels];
        samples_[2 * frame + 1] = pcm[i * channels + channels - 1];
    }
    written_.store(head + frames, std::memory_order_release);
    return frames;
}

void PcmQueue::render(std::span<int16_t> stereo) noexcept {
    if (paused_.load() || stereo.size() % 2) {
        std::fill(stereo.begin(), stereo.end(), 0);
        return;
    }
    const auto tail = read_.load(std::memory_order_relaxed);
    const auto available = written_.load(std::memory_order_acquire) - tail;
    const auto frames = std::min<size_t>(stereo.size() / 2, available);
    const auto offset = tail % capacity;
    const auto first = std::min<size_t>(frames, capacity - offset);
    auto next = std::copy_n(samples_.data() + offset * 2, first * 2, stereo.begin());
    auto end = std::copy_n(samples_.data(), (frames - first) * 2, next);
    read_.store(tail + frames, std::memory_order_release);
    if (frames < stereo.size() / 2) {
        std::fill(end, stereo.end(), 0);
        missing_.fetch_add(stereo.size() / 2 - frames, std::memory_order_relaxed);
    }
}

namespace {
constexpr UInt32 stereo_bytes = 2 * sizeof(int16_t);

OSStatus render_pcm(void* context, AudioUnitRenderActionFlags*, const AudioTimeStamp*,
                    UInt32, UInt32 frames, AudioBufferList* buffers) noexcept {
    if (!buffers || buffers->mNumberBuffers != 1) return kAudio_ParamError;
    auto& buffer = buffers->mBuffers[0];
    if (buffer.mNumberChannels != 2 || !buffer.mData || frames > buffer.mDataByteSize / stereo_bytes)
        return kAudio_ParamError;
    buffer.mDataByteSize = frames * stereo_bytes;
    static_cast<PcmQueue*>(context)->render({static_cast<int16_t*>(buffer.mData), size_t(frames) * 2});
    return noErr;
}
}

struct AudioOutput::Device {
    AudioUnit unit{};
    bool initialized{}, running{};

    ~Device() {
        if (running) AudioOutputUnitStop(unit);
        if (initialized) AudioUnitUninitialize(unit);
        if (unit) AudioComponentInstanceDispose(unit);
    }
};

AudioOutput::AudioOutput() = default;
AudioOutput::~AudioOutput() = default;

void AudioOutput::start() {
    if (device_) return;
    const AudioComponentDescription description{
        kAudioUnitType_Output, kAudioUnitSubType_DefaultOutput, kAudioUnitManufacturer_Apple, 0, 0};
    auto component = AudioComponentFindNext(nullptr, &description);
    auto device = std::make_unique<Device>();
    if (!component || AudioComponentInstanceNew(component, &device->unit) != noErr)
        throw std::runtime_error("audio_device_unavailable");

    const AudioStreamBasicDescription format{
        PcmQueue::rate, kAudioFormatLinearPCM, kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
        stereo_bytes, 1, stereo_bytes, 2, 16, 0};
    const AURenderCallbackStruct callback{render_pcm, &queue_};
    if (AudioUnitSetProperty(device->unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0,
                             &format, sizeof format) != noErr ||
        AudioUnitSetProperty(device->unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
                             0, &callback, sizeof callback) != noErr ||
        AudioUnitInitialize(device->unit) != noErr)
        throw std::runtime_error("audio_device_configuration");
    device->initialized = true;
    if (AudioOutputUnitStart(device->unit) != noErr)
        throw std::runtime_error("audio_device_start");
    device->running = true;
    device_ = std::move(device);
}
}

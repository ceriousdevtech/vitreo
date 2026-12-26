// SPDX-License-Identifier: LGPL-2.1-only
/// @file audio_activity.cpp
/// @brief Per-process output activity from the CoreAudio HAL.

#include "platform/audio_activity.hpp"

#include <CoreAudio/CoreAudio.h>

#include <atomic>

namespace vitreo::platform {

namespace {
std::atomic<bool> g_output_opened{false};
}

void note_audio_output_opened() noexcept {
    g_output_opened.store(true, std::memory_order_release);
}

bool audio_output_running() noexcept {
    if (!g_output_opened.load(std::memory_order_acquire)) return false;
    AudioObjectPropertyAddress address{
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioDeviceID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0,
                                   nullptr, &size, &device) != noErr ||
        device == kAudioObjectUnknown) {
        return false;
    }
    // AudioHardware.h: DeviceIsRunning is this process's own IO on the
    // device; DeviceIsRunningSomewhere is any process's.
    address.mSelector = kAudioDevicePropertyDeviceIsRunning;
    UInt32 running = 0;
    size = sizeof(running);
    return AudioObjectGetPropertyData(device, &address, 0, nullptr, &size,
                                      &running) == noErr &&
           running != 0;
}

} // namespace vitreo::platform

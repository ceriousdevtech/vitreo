// SPDX-License-Identifier: LGPL-2.1-only
//
// The list of capture devices behind DirectSoundCaptureEnumerate,
// GetDeviceID, waveInGetNumDevs and IMMDeviceEnumerator. An app may ask for it
// many times a frame, so it is kept between calls; a device that arrives or
// leaves must still show up.
// These run against the real host inputs, and skip where none exists.

#include "audio/contracts/audio_capture.hpp"

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

namespace {

using vitreo::audio::create_audio_capture;
using vitreo::audio::IAudioCapture;
using Clock = std::chrono::steady_clock;

constexpr const char* kUid = "app.vitreo.tests.capture-devices";

bool listed(IAudioCapture& capture) {
    const auto devices = capture.devices();
    return std::ranges::any_of(devices, [](const auto& d) { return d.uid == kUid; });
}

bool becomes(IAudioCapture& capture, bool present) {
    const auto until = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < until) {
        if (listed(capture) == present) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

/// An aggregate of one input that only this process sees.
AudioObjectID aggregate_of(const std::string& input_uid) {
    const auto text = [](const char* s) {
        return CFStringCreateWithCString(nullptr, s, kCFStringEncodingUTF8);
    };
    const auto dictionary = [] {
        return CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                         &kCFTypeDictionaryValueCallBacks);
    };
    const auto set = [&](CFMutableDictionaryRef d, const char* key, CFTypeRef value) {
        CFStringRef k = text(key);
        CFDictionarySetValue(d, k, value);
        CFRelease(k);
    };
    const auto set_text = [&](CFMutableDictionaryRef d, const char* key, const char* value) {
        CFStringRef v = text(value);
        set(d, key, v);
        CFRelease(v);
    };
    CFMutableDictionaryRef sub = dictionary();
    set_text(sub, kAudioSubDeviceUIDKey, input_uid.c_str());
    const void* subs[] = {sub};
    CFArrayRef list = CFArrayCreate(nullptr, subs, 1, &kCFTypeArrayCallBacks);
    CFMutableDictionaryRef description = dictionary();
    set_text(description, kAudioAggregateDeviceUIDKey, kUid);
    set_text(description, kAudioAggregateDeviceNameKey, "Vitreo test input");
    set_text(description, kAudioAggregateDeviceMainSubDeviceKey, input_uid.c_str());
    set(description, kAudioAggregateDeviceSubDeviceListKey, list);
    const int one = 1;
    CFNumberRef yes = CFNumberCreate(nullptr, kCFNumberIntType, &one);
    set(description, kAudioAggregateDeviceIsPrivateKey, yes);
    AudioObjectID device = kAudioObjectUnknown;
    if (AudioHardwareCreateAggregateDevice(description, &device) != noErr) {
        device = kAudioObjectUnknown;
    }
    CFRelease(yes);
    CFRelease(description);
    CFRelease(list);
    CFRelease(sub);
    return device;
}

TEST(CoreAudioCaptureDevices, AskingAgainDoesNotAskTheAudioServer) {
    auto capture = create_audio_capture();
    ASSERT_NE(capture, nullptr);
    const auto first = capture->devices();
    if (first.empty()) GTEST_SKIP() << "no input device";
    // Far below what 4,000 rounds of messages to coreaudiod take.
    const auto start = Clock::now();
    for (int i = 0; i < 2000; ++i) {
        ASSERT_EQ(capture->devices().size(), first.size());
        (void)capture->default_device();
    }
    EXPECT_LT(Clock::now() - start, std::chrono::milliseconds(500));
}

TEST(CoreAudioCaptureDevices, ADeviceThatArrivesOrLeavesShows) {
    auto capture = create_audio_capture();
    ASSERT_NE(capture, nullptr);
    const auto before = capture->devices();
    if (before.empty()) GTEST_SKIP() << "no input device";
    ASSERT_FALSE(listed(*capture));
    // Twice: the second one has to be noticed by listeners set again.
    for (int round = 0; round < 2; ++round) {
        const AudioObjectID device = aggregate_of(before.front().uid);
        if (device == kAudioObjectUnknown) GTEST_SKIP() << "no aggregate device can be made";
        const bool arrived = becomes(*capture, true);
        EXPECT_EQ(AudioHardwareDestroyAggregateDevice(device), noErr);
        EXPECT_TRUE(arrived) << "round " << round;
        EXPECT_TRUE(becomes(*capture, false)) << "round " << round;
    }
}

}  // namespace

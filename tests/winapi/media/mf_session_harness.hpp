// Test harness shared by the sink, grabber and session tests: a guest
// IMFSampleGrabberSinkCallback(2) that logs every call in the format
// tools/oracle_probe/mf_m6_sink_sections.c logs it ("g.OnClockStart(>0,0)",
// "g.OnProcessSample(MFMediaType_Audio,0,0,100000,1764)", ...), and the
// probe's settle rule (wait until no call arrived for a while).
#pragma once

#include "mf_platform_fixture.hpp"

#include "audio/contracts/audio_renderer.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vitreo::winapi::mftest {

/// A push voice whose engine is the test (played frames on demand).
class FakePushAudio final : public audio::IAudioPushVoice {
public:
    explicit FakePushAudio(const audio::PcmFormat& f) : format(f), gains(f.channels, 1.0f) {}
    bool start() override { started = true; ++starts; return true; }
    void pause() override { started = false; }
    void reset() override {
        std::lock_guard<std::mutex> lock(mu);
        queued = 0;
        played = 0;
        ++resets;
    }
    u32 padding_frames() const override {
        std::lock_guard<std::mutex> lock(mu);
        return static_cast<u32>(queued - played);
    }
    bool submit(const u8* frames, u32 count, bool) override {
        std::lock_guard<std::mutex> lock(mu);
        bytes.insert(bytes.end(), frames, frames + static_cast<usize>(count) * format.block_align());
        queued += count;
        return true;
    }
    void engine_pass(u64) override { passes.fetch_add(1); }
    u64 played_frames() const override {
        std::lock_guard<std::mutex> lock(mu);
        return played;
    }
    u32 latency_frames() const override { return 0; }
    void set_channel_gains(const float* v, u32 n) override {
        std::lock_guard<std::mutex> lock(mu);
        gains.assign(v, v + n);
    }
    bool set_rate_ratio(double r) override {
        if (!(r >= 0.5 && r <= 2.0)) return false;
        ratio = r;
        return true;
    }
    void play(u64 frames) {
        std::lock_guard<std::mutex> lock(mu);
        played = std::min<u64>(queued, played + frames);
    }
    std::vector<float> gain_list() {
        std::lock_guard<std::mutex> lock(mu);
        return gains;
    }
    audio::PcmFormat format;
    mutable std::mutex mu;
    std::vector<float> gains;
    std::vector<u8> bytes;
    u64 queued{0}, played{0};
    std::atomic<u64> passes{0};
    std::atomic<bool> started{false};
    int starts{0}, resets{0};
    double ratio{1.0};
};

class FakeAudioDevice final : public audio::IAudioRenderer {
public:
    std::unique_ptr<audio::IAudioVoice> create_voice(const audio::PcmFormat&, const u8*, u32) override { return {}; }
    std::unique_ptr<audio::IAudioPushVoice> create_push_voice(const audio::PcmFormat& f, u32, bool rate) override {
        rate_adjust = rate;
        auto v = std::make_unique<FakePushAudio>(f);
        last = v.get();
        ++made;
        return v;
    }
    FakePushAudio* last{nullptr};
    int made{0};
    bool rate_adjust{false};
};

struct FakeGrabberCallback {
    GuestAddr cell{0};
    bool v2{false};
    u32 sample_hr{0};
    i64 time_base{0};  ///< when set, sample times print as now+delta
    std::mutex mu;
    std::vector<std::string> order;
    std::vector<std::vector<u64>> sample_args;  ///< raw arguments of each OnProcessSample(Ex)
    std::vector<std::thread::id> sample_threads;
    std::vector<GuestAddr> sample_attrs;        ///< OnProcessSampleEx's IMFAttributes
    std::function<void(Marshaler&, const u64*, usize)> on_sample;  ///< runs inside the call

    void add(const std::string& s) {
        std::lock_guard<std::mutex> lock(mu);
        order.push_back(s);
    }
    std::string take() {
        std::lock_guard<std::mutex> lock(mu);
        std::string out;
        for (const auto& s : order) out += (out.empty() ? "" : ",") + s;
        order.clear();
        return out.empty() ? "none" : out;
    }
    usize count() {
        std::lock_guard<std::mutex> lock(mu);
        return order.size();
    }
};

inline std::string grabber_sys_text(i64 t) { return t > 0 ? ">0" : t == 0 ? "0" : "<0"; }
inline std::string grabber_off_text(i64 o) {
    return o == static_cast<i64>(mfsession::kPRESENTATION_CURRENT_POSITION) ? "CURRENT" : std::to_string(o);
}

/// The fixture the M6 sink and session tests derive from (over any
/// MfPlatformFixture-derived base: the session tests need the reader's
/// media sources).
template <class Base>
class MfSessionFixtureT : public Base {
protected:
/// A guest grabber callback (a fake guest object); the calls arrive in the
/// test's bitness (64-bit values take two x86 slots).
std::shared_ptr<FakeGrabberCallback> make_grabber_callback(bool v2) {
    auto& fx = *this;
    auto g = std::make_shared<FakeGrabberCallback>();
    g->v2 = v2;
    std::vector<MfGuid> iids{mfsession::IID_IMFClockStateSink, mfsession::IID_IMFSampleGrabberSinkCallback};
    if (v2) iids.push_back(mfsession::IID_IMFSampleGrabberSinkCallback2);
    g->cell = fx.make_fake(iids);
    FakeGuestObject& f = fx.fake(g->cell);
    const bool is64 = fx.is64;
    auto arg64 = [is64](const u64* a, usize i) -> i64 {
        // Slot @p i counted on x64; on x86 every earlier 64-bit argument took two.
        return is64 ? static_cast<i64>(a[i]) : static_cast<i64>((a[i] & 0xFFFFFFFFull) | (a[i + 1] << 32));
    };
    std::weak_ptr<FakeGrabberCallback> w = g;
    f.slots[3] = [w, arg64, is64](Marshaler&, const u64* a, usize) {
        auto p = w.lock();
        if (p) p->add("g.OnClockStart(" + grabber_sys_text(arg64(a, 1)) + "," + grabber_off_text(arg64(a, is64 ? 2 : 3)) + ")");
        return 0u;
    };
    const char* names[] = {"OnClockStop", "OnClockPause", "OnClockRestart"};
    for (u32 s = 4; s <= 6; ++s) {
        f.slots[s] = [w, n = std::string(names[s - 4])](Marshaler&, const u64*, usize) {
            if (auto p = w.lock()) p->add("g." + n + "()");
            return 0u;
        };
    }
    f.slots[7] = [w, is64](Marshaler&, const u64* a, usize) {
        const u32 bits = static_cast<u32>(a[is64 ? 2 : 3]);
        float r = 0;
        std::memcpy(&r, &bits, 4);
        char b[32];
        std::snprintf(b, sizeof b, "%g", static_cast<double>(r));
        if (auto p = w.lock()) p->add(std::string("g.OnClockSetRate(") + b + ")");
        return 0u;
    };
    f.slots[8] = [w](Marshaler&, const u64* a, usize) {
        if (auto p = w.lock()) p->add(std::string("g.OnSetPresentationClock(") + (a[1] ? "clock" : "NULL") + ")");
        return 0u;
    };
    auto sample = [w, arg64, is64, &fx](bool ex) {
        return [w, arg64, is64, ex, &fx](Marshaler& m, const u64* a, usize n) -> u32 {
            auto p = w.lock();
            if (!p) return 0u;
            MfGuid major{};
            (void)MfAttributeStore::read_guid(m, static_cast<GuestAddr>(a[1]), major);
            const std::string mname = major == mfguid::MFMediaType_Audio ? "MFMediaType_Audio"
                                      : major == mfguid::MFMediaType_Video ? "MFMediaType_Video" : "?";
            const usize t = 3, d = is64 ? 4 : 5, sz = is64 ? 6 : 8;
            const i64 time = arg64(a, t);
            const std::string ts = p->time_base ? "now+" + std::to_string(time - p->time_base) : std::to_string(time);
            {
                std::lock_guard<std::mutex> lock(p->mu);
                p->sample_args.emplace_back(a, a + n);
                p->sample_threads.push_back(std::this_thread::get_id());
                if (ex) p->sample_attrs.push_back(static_cast<GuestAddr>(a[sz + 1]));
            }
            p->add(std::string("g.") + (ex ? "OnProcessSampleEx(" : "OnProcessSample(") + mname + "," +
                   std::to_string(static_cast<u32>(a[2])) + "," + ts + "," + std::to_string(arg64(a, d)) + "," +
                   std::to_string(static_cast<u32>(a[sz])) + ")");
            if (p->on_sample) p->on_sample(m, a, n);
            (void)fx;
            return p->sample_hr;
        };
    };
    f.slots[9] = sample(false);
    f.slots[10] = [w](Marshaler&, const u64*, usize) {
        if (auto p = w.lock()) p->add("g.OnShutdown()");
        return 0u;
    };
    if (v2) f.slots[11] = sample(true);
    return g;
}
};
using MfSessionFixture = MfSessionFixtureT<MfPlatformFixture>;

/// The probe's settle(): until no call arrived for 150 ms (bounded 3 s).
inline void settle_calls(FakeGrabberCallback& g) {
    usize last = static_cast<usize>(-1);
    int stable = 0;
    for (int i = 0; i < 100 && stable < 5; ++i) {
        const usize n = g.count();
        if (n == last) ++stable;
        else {
            stable = 0;
            last = n;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
}

}  // namespace vitreo::winapi::mftest

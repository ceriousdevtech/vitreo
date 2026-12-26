// SPDX-License-Identifier: LGPL-2.1-only
//
// Zero-copy decoding, timed. Disabled by default; run on an
// idle machine (no build, no ctest, no guest app):
//
//   build/tests/vitreo_mf_metal_tests --gtest_also_run_disabled_tests \
//       --gtest_filter='*MfD3DBench*'
//
// Arms per stream (300 frames at 1080p60), VITREO_BENCH_REPS interleaved
// repetitions (default 15) of 4 passes each, the order alternating, paired
// medians (the method of bench_mft_decode.cpp):
//   ref:  media/apple IVideoDecoder and, per picture, the backend's
//         create_texture_2d_over_surface over its IOSurface -- the zero-copy
//         decode with no Media Foundation layer;
//   d3d:  MfVideoDecoderMft in D3D11 mode through IMFTransform slots 24 / 25,
//         NULL output samples, each released at once (HEVC: zero copy;
//         H.264: one GPU copy into a slice of its output array, M7 D1);
//   copy: H.264 with MF_SA_D3D11_SHARED (one GPU copy per frame into a
//         keyed-mutex array), reported only; HEVC with SHARED outputs nothing
//         (recorded "[stream SHARED=1] outputs=0"), so no HEVC copy arm.
// Reported: frames/s, process CPU-seconds per 1,000 frames (getrusage), the
// median first-input-to-first-output latency (decoder creation not included
// for ref; the MFT's configured before the clock starts), and d3d's overhead
// against ref (of the medians and the paired median). Gate: zero-copy d3d vs
// ref <= 5 % fps and <= 10 % CPU, paired median, enforced with EXPECT_LE for
// HEVC; H.264's slice copy is the cost of Windows' texture-array output (M7
// decision 1), reported only.
#include "mf_d3d11_metal_fixture.hpp"

#include "graphics/contracts/backend_device.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
namespace dx = vitreo::winapi::mfdxgi;

namespace {

struct Result {
    double fps{0}, cpu_per_1000{0};
    double first_ms{0};  // first input submitted -> first output in hand
};

const int kReps = [] {
    const char* e = std::getenv("VITREO_BENCH_REPS");
    const int n = e ? std::atoi(e) : 0;
    return n > 0 ? n : 15;
}();
constexpr usize kLoops = 4;

double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

double cpu_seconds() {
    rusage u{};
    getrusage(RUSAGE_SELF, &u);
    return static_cast<double>(u.ru_utime.tv_sec + u.ru_stime.tv_sec) +
           static_cast<double>(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

class MfD3DBench : public MfD3D11MetalFixture {
protected:
    void SetUp() override {
        MfD3D11MetalFixture::SetUp();
        if (IsSkipped()) return;
        // The fixture's CoTaskMem substitute is a bump region; a long run
        // needs the blocks back: a free list per 16-byte size class over it.
        mgr.services().task_alloc = [this](u64 size) -> GuestAddr {
            std::lock_guard<std::mutex> lock(task_mu);
            const u64 n = (size + 15) & ~u64{15};
            auto& list = task_free_lists[n];
            if (!list.empty()) {
                const GuestAddr p = list.back();
                list.pop_back();
                task_size[p] = n;
                return p;
            }
            const GuestAddr p = bench_task_next;
            if (p + n > TASK + TASK_SIZE) return 0;
            bench_task_next += n;
            task_size[p] = n;
            return p;
        };
        mgr.services().task_free = [this](GuestAddr p) {
            std::lock_guard<std::mutex> lock(task_mu);
            auto it = task_size.find(p);
            if (it == task_size.end()) return;
            task_free_lists[it->second].push_back(p);
            task_size.erase(it);
        };
    }
    std::mutex task_mu;
    std::map<u64, std::vector<GuestAddr>> task_free_lists;
    std::map<GuestAddr, u64> task_size;
    GuestAddr bench_task_next{TASK + TASK_SIZE / 2};  // clear of what SetUp already handed out
    u32 pull_null(GuestAddr t, GuestAddr& sample) {
        if (!m_db) {
            m_db = alloc(32);
            m_status = out_ptr();
        }
        fill(m_db, 32, 0);
        const u32 h = T(t, kTProcessOutput, {0, 1, m_db, m_status});
        sample = h == S_OK_HR ? static_cast<GuestAddr>(rd_ptr(m_db + 8)) : 0;
        return h;
    }
    GuestAddr m_db{0}, m_status{0};

    Result ref(vitreo::media::VideoCodec codec, const mediatest::EsStream& s) {
        auto d = vitreo::media::create_video_decoder(codec);
        auto& dev = ::vitreo::graphics::MetalDevice::instance();
        usize frames = 0;
        double first_ms = 0;
        const double c0 = cpu_seconds();
        const auto t0 = std::chrono::steady_clock::now();
        auto take = [&](bool wait) {
            while (auto p = d->next_output(wait)) {
                ::vitreo::graphics::BackendTexture2DDesc desc{};
                desc.width = p->format.coded_width;
                desc.height = p->format.coded_height;
                desc.pixel_format = p->image->bytes_per_sample() == 2 ? ::vitreo::graphics::PixelFormat::P010 : ::vitreo::graphics::PixelFormat::NV12;
                desc.shader_resource = true;
                auto tex = dev.create_texture_2d_over_surface(desc, p->image->native_surface(), p->image);
                EXPECT_NE(tex, nullptr);
                if (frames++ == 0) first_ms = ms_since(t0);
            }
        };
        for (usize l = 0; l < kLoops; ++l) {
            for (usize i = 0; i < s.aus.size(); ++i) {
                vitreo::media::VideoInput in;
                in.annexb = std::span<const u8>(s.bytes.data() + s.aus[i].offset, s.aus[i].size);
                in.pts = s.aus[i].pts;
                in.has_pts = true;
                in.duration = 166667;
                in.has_duration = true;
                in.index = l * s.aus.size() + i;
                EXPECT_EQ(d->decode(in), vitreo::media::DecodeStatus::Accepted);
                take(true);
            }
            d->drain();
            take(true);
        }
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_EQ(frames, kLoops * s.aus.size());
        return {frames / secs, (cpu_seconds() - c0) * 1000.0 / static_cast<double>(frames), first_ms};
    }
    Result mft(const char* stream, const std::vector<GuestAddr>& samples, bool copy) {
        std::vector<std::pair<MfGuid, u32>> attrs;
        if (copy) attrs = {{dx::MF_SA_D3D11_SHARED, 1}, {dx::MF_SA_D3D11_BINDFLAGS, 0x8}};
        const GuestAddr t = decoder(stream, true, attrs);
        const MfGuid sub = out_subtype(stream);
        usize frames = 0;
        double first_ms = 0;
        std::chrono::steady_clock::time_point t0;
        auto pull = [&] {
            for (int guard = 0; guard < 64; ++guard) {
                GuestAddr smp = 0;
                const u32 h = pull_null(t, smp);
                if (h == S_OK_HR) {
                    if (frames++ == 0) first_ms = ms_since(t0);
                    (void)release(MfIface::Sample, smp);
                    continue;
                }
                if (h == kMfETransformStreamChange) {
                    EXPECT_EQ(set_output_subtype(t, &sub), S_OK_HR);
                    continue;
                }
                if (h != kMfETransformNeedMoreInput) ADD_FAILURE() << "ProcessOutput -> " << hex8(h);
                break;
            }
        };
        const double c0 = cpu_seconds();
        t0 = std::chrono::steady_clock::now();
        for (usize l = 0; l < kLoops; ++l) {
            for (GuestAddr smp : samples) {
                u32 h = process_input(t, smp);
                while (h == kMfENotAccepting) {
                    pull();
                    h = process_input(t, smp);
                }
                EXPECT_EQ(h, S_OK_HR);
                pull();
            }
            (void)T(t, kTProcessMessage, {kMftMessageCommandDrain, 0});
            pull();
        }
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_EQ(frames, kLoops * samples.size());
        (void)release(MfIface::Transform, t);
        return {frames / secs, (cpu_seconds() - c0) * 1000.0 / static_cast<double>(frames), first_ms};
    }
    void run(const char* name, vitreo::media::VideoCodec codec) {
        const bool zero_copy = codec == vitreo::media::VideoCodec::Hevc;
        const auto& s = mediatest::cached(name);
        std::vector<GuestAddr> samples;
        for (usize i = 0; i < s.aus.size(); ++i) samples.push_back(au_sample(s, i, 166667));
        (void)ref(codec, s);  // warm-up
        std::vector<Result> r, z, c;
        std::vector<double> fps_ratio, cpu_ratio;
        for (int rep = 0; rep < kReps; ++rep) {
            if (rep % 2 == 0) {
                r.push_back(ref(codec, s));
                z.push_back(mft(name, samples, false));
            } else {
                z.push_back(mft(name, samples, false));
                r.push_back(ref(codec, s));
            }
            c.push_back(zero_copy ? Result{} : mft(name, samples, true));
            fps_ratio.push_back(z.back().fps / r.back().fps);
            cpu_ratio.push_back(z.back().cpu_per_1000 / r.back().cpu_per_1000);
        }
        for (GuestAddr smp : samples) (void)release(MfIface::Sample, smp);
        std::sort(fps_ratio.begin(), fps_ratio.end());
        std::sort(cpu_ratio.begin(), cpu_ratio.end());
        auto med = [](std::vector<Result> v, bool fps) -> double {
            if (v.empty()) return 0.0;
            std::sort(v.begin(), v.end(), [fps](const Result& a, const Result& b) {
                return fps ? a.fps < b.fps : a.cpu_per_1000 < b.cpu_per_1000;
            });
            return fps ? v[v.size() / 2].fps : v[v.size() / 2].cpu_per_1000;
        };
        const double rf = med(r, true), zf = med(z, true), cf = med(c, true);
        const double rc = med(r, false), zc = med(z, false), cc = med(c, false);
        auto med_first = [](std::vector<Result> v) {
            std::sort(v.begin(), v.end(), [](const Result& a, const Result& b) { return a.first_ms < b.first_ms; });
            return v[v.size() / 2].first_ms;
        };
        const double rl = med_first(r), zl = med_first(z), cl = med_first(c);
        const double fps_loss = (1.0 - fps_ratio[fps_ratio.size() / 2]) * 100.0;
        const double cpu_gain = (cpu_ratio[cpu_ratio.size() / 2] - 1.0) * 100.0;
        std::printf("| %s | ref %.1f fps %.3f cpu | d3d %.1f fps %.3f cpu | copy %.1f fps %.3f cpu | paired d3d vs ref: "
                    "%+.1f %% fps loss, %+.1f %% cpu | gate %s |\n",
                    name, rf, rc, zf, zc, cf, cc, fps_loss, cpu_gain,
                    !zero_copy ? "n/a (slice copy)" : fps_loss <= 5.0 && cpu_gain <= 10.0 ? "PASS" : "FAIL");
        std::printf("| %s | first input -> first output (median ms): ref %.2f, d3d %.2f, copy %.2f |\n", name, rl, zl, cl);
        std::fflush(stdout);
        // The gate is enforced, not only printed (a FAIL fails the run).
        if (!zero_copy) return;
        EXPECT_LE(fps_loss, 5.0) << name << ": fps loss against the no-MF reference";
        EXPECT_LE(cpu_gain, 10.0) << name << ": CPU-seconds overhead against the no-MF reference";
    }
};

INSTANTIATE_TEST_SUITE_P(X64, MfD3DBench, ::testing::Values(true), bits_name);

TEST_P(MfD3DBench, DISABLED_ZeroCopy) {
    double load[3] = {};
    if (getloadavg(load, 3) > 0) std::printf("1-minute load %.2f\n", load[0]);
    run("h264_bench_1080p60", vitreo::media::VideoCodec::H264);
    run("hevc_bench_1080p60", vitreo::media::VideoCodec::Hevc);
    run("hevc10_bench_1080p60", vitreo::media::VideoCodec::Hevc);
}

}  // namespace

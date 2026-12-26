// MFCreateMediaBufferFromMediaType and the 2D buffers of the FourCCs M0 did
// not grid. Each test re-runs the probe's own procedure on Vitreo's objects
// and compares the whole section line by line:
// mf_m1_addenda_probe{64,32}.expected "Buffer from type audio grid", "Buffer
// from type video grid", "2D buffer addenda" (tools/oracle_probe/
// mf_m1_addenda_probe.c), mf_platform_probe "Buffer addenda" (the from-type
// rows) and mf_core_probe "MFCreateMediaBufferFromMediaType". The pointer's
// 64-byte alignment ("align64=") is the heap's luck, not a contract, and is
// left out of the comparison.
#include "mf_platform_fixture.hpp"
#include "mf_oracle_replay.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"

#include <cstdarg>
#include <cstdio>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
using namespace vitreo::winapi::mfguid;

namespace {

std::string fmt(const char* f, ...) {
    char b[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}
u32 fcc(const char* s) {
    return static_cast<u32>(s[0]) | (static_cast<u32>(s[1]) << 8) | (static_cast<u32>(s[2]) << 16) |
           (static_cast<u32>(s[3]) << 24);
}
std::string strip_align64(std::string s) {
    const usize at = s.find(" align64=");
    if (at != std::string::npos) s.erase(at, 10);
    // A Binary / Script buffer without dwMinAlignment is a plain heap block
    // (8-byte aligned on x86): whether it lands on 16 is the heap's luck.
    if ((s.rfind("Binary", 0) == 0 || s.rfind("Script", 0) == 0) && s.find(" align=") == std::string::npos) {
        if (const usize a = s.find(" align16="); a != std::string::npos) s.erase(a, 10);
    }
    return s;
}

enum : u32 { Lock = 3, Unlock = 4, GetCurrentLength = 5, GetMaxLength = 7 };
enum : u32 { Lock2D = 3, Unlock2D = 4, IsContiguousFormat = 6, GetContiguousLength = 7 };

class MfBufferFromTypeTest : public MfPlatformFixture {
protected:
    std::vector<std::string> out;
    enum class Style { Addenda, Platform };

    void put(std::string s) { out.push_back(std::move(s)); }
    void compare(const Recording& r, const std::string& section, usize first = 0, usize count = SIZE_MAX) {
        std::vector<std::string> want = r.section(section);
        want = std::vector<std::string>(want.begin() + static_cast<long>(first),
                                        want.begin() + static_cast<long>(std::min(want.size(), first + count)));
        for (usize i = 0; i < std::max(want.size(), out.size()); ++i) {
            const std::string w = i < want.size() ? strip_align64(want[i]) : "<missing>";
            const std::string g = i < out.size() ? out[i] : "<missing>";
            EXPECT_EQ(g, w) << section << " line " << first + i;
            if (g != w) break;
        }
        EXPECT_EQ(out.size(), want.size()) << section;
        out.clear();
    }
    GuestAddr new_type() {
        const GuestAddr o = out_ptr();
        EXPECT_EQ(mgr.create_object(marshaler, MfIface::MediaType, o), S_OK_HR);
        return static_cast<GuestAddr>(rd_ptr(o));
    }
    MfAttributeStore& st(GuestAddr t) { return mgr.table().find_as<MfAttributeObject>(t)->attrs; }
    GuestAddr audio_type(const MfGuid* sub, u32 rate, u32 ch, u32 bits, u32 block, u32 avg) {
        const GuestAddr t = new_type();
        st(t).set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (sub) st(t).set_guid(marshaler, MF_MT_SUBTYPE, *sub);
        if (rate) st(t).set_u32(marshaler, MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        if (ch) st(t).set_u32(marshaler, MF_MT_AUDIO_NUM_CHANNELS, ch);
        if (bits) st(t).set_u32(marshaler, MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
        if (block) st(t).set_u32(marshaler, MF_MT_AUDIO_BLOCK_ALIGNMENT, block);
        if (avg) st(t).set_u32(marshaler, MF_MT_AUDIO_AVG_BYTES_PER_SECOND, avg);
        return t;
    }
    GuestAddr video_type(const MfGuid* sub, u32 w, u32 hh) {
        const GuestAddr t = new_type();
        st(t).set_guid(marshaler, MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (sub) st(t).set_guid(marshaler, MF_MT_SUBTYPE, *sub);
        if (w) st(t).set_u64(marshaler, MF_MT_FRAME_SIZE, (u64{w} << 32) | hh);
        return t;
    }
    void release_type(GuestAddr t) { (void)mgr.table().release(marshaler, t); }
    std::pair<u32, u32> out32(MfIface i, GuestAddr self, u32 slot) {
        const GuestAddr p = alloc(4);
        fill(p, 4, 0xCC);
        const u32 h_ = hr(i, self, slot, {p});
        return {h_, rd32(p)};
    }

    /// mf_m1_addenda_probe.c / mf_platform_probe.c type_buffer_row.
    void type_buffer_row(const std::string& name, GuestAddr t, i64 dur, u32 min, u32 align, Style style) {
        const GuestAddr po = out_ptr();
        const u32 h_ = mgr.buffers().create_from_media_type(marshaler, t, dur, min, align, po);
        if (h_ != S_OK_HR) {
            if (pending_av()) clear_pending();
            put(fmt("%s -> %08x", name.c_str(), h_));
            return;
        }
        const GuestAddr b = static_cast<GuestAddr>(rd_ptr(po));
        const u32 max = out32(MfIface::MediaBuffer, b, GetMaxLength).second;
        const u32 cur = out32(MfIface::MediaBuffer, b, GetCurrentLength).second;
        auto [qh, b2] = qi(MfIface::MediaBuffer, b, MfObjectTable::iid(MfIface::Buffer2D));
        if (qh == S_OK_HR) {
            const GuestAddr ps = out_ptr(), pp = alloc(4);
            EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Lock2D, {ps, pp}), S_OK_HR);
            EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
            const i32 pitch = static_cast<i32>(rd32(pp));
            const u32 contig = out32(MfIface::Buffer2D2, b2, GetContiguousLength).second;
            put(fmt("%s -> %08x max=%u cur=%u 2d=1 pitch=%d", name.c_str(), h_, max, cur, pitch) +
                (style == Style::Addenda ? fmt(" contig=%u", contig) : std::string()));
            (void)release(MfIface::Buffer2D2, b2);
        } else {
            const GuestAddr pp = out_ptr();
            EXPECT_EQ(hr(MfIface::MediaBuffer, b, Lock, {pp, 0, 0}), S_OK_HR);
            const GuestAddr p = static_cast<GuestAddr>(rd_ptr(pp));
            EXPECT_EQ(hr(MfIface::MediaBuffer, b, Unlock), S_OK_HR);
            const MfGuid major = mfconv_major(t);
            if (style == Style::Addenda || major == MFMediaType_Audio || major == MFMediaType_Video)
                put(strip_align64(fmt("%s -> %08x max=%u cur=%u 2d=0 align16=%d", name.c_str(), h_, max, cur, (p & 15) == 0 ? 1 : 0)));
            else
                put(fmt("%s -> %08x max=%u cur=%u 2d=0", name.c_str(), h_, max, cur));
        }
        EXPECT_EQ(release(MfIface::MediaBuffer, b), 0u);
    }
    MfGuid mfconv_major(GuestAddr t) { return st(t).get_guid(MF_MT_MAJOR_TYPE).value_or(MfGuid{}); }
};

TEST_P(MfBufferFromTypeTest, AudioGridMatchesRecording) {
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    // Rows past the test heap (82 MB .. 4 GB buffers): a lazily committed
    // address stands in for the storage (MfPlatServices::heap_alloc allows
    // a lazily committed region), as nothing touches it.
    auto real_alloc = mgr.services().heap_alloc;
    auto real_free = mgr.services().heap_free;
    mgr.services().heap_alloc = [&](u64 size, u32 align) -> GuestAddr {
        if (size <= HEAP_SIZE) return real_alloc(size, align);
        // A 32-bit guest has no 2 GiB of address space to give (recorded x86
        // "avgmax dur=2147483647 -> 8007000e").
        if (!is64 && size > 0x80000000ull) return 0;
        return GuestAddr{0x80000000u};
    };
    mgr.services().heap_free = [&](GuestAddr p) { if (p != 0x80000000u) real_free(p); };
    const i64 durs[] = {0, 1, 10000, 100000, 333333, 10000000};
    const u32 blocks[] = {1, 2, 3, 4, 6, 8, 12, 16, 18, 24, 32, 48};
    const u32 aligns[] = {0, 1, 3, 7, 15, 31, 63, 127, 255, 511, 4095, 16, 100};
    const MfGuid mp3 = base_with(0x55), ac3 = MFAudioFormat_Dolby_AC3;
    struct Sub { const MfGuid* g; const char* n; };
    const Sub subs[] = {{&MFAudioFormat_PCM, "PCM"}, {&MFAudioFormat_Float, "Float"}, {&MFAudioFormat_AAC, "AAC"},
                        {&mp3, "MP3"}, {&ac3, "AC3"}, {nullptr, "nosub"}};
    const Style A = Style::Addenda;
    for (const Sub& s : subs)
        for (u32 b : blocks) {
            const GuestAddr t = audio_type(s.g, 48000, 2, 16, b, b * 48000);
            for (i64 d : durs)
                type_buffer_row(fmt("audio %s b%u avg%u dur=%lld", s.n, b, b * 48000, static_cast<long long>(d)), t, d, 0, 0, A);
            release_type(t);
        }
    {
        GuestAddr t = audio_type(&MFAudioFormat_PCM, 44100, 2, 16, 4, 176400);
        for (i64 d : durs) type_buffer_row(fmt("audio PCM b4 avg176400 dur=%lld", static_cast<long long>(d)), t, d, 0, 0, A);
        release_type(t);
        t = audio_type(&MFAudioFormat_Float, 44100, 6, 32, 24, 1000003);
        for (i64 d : durs) type_buffer_row(fmt("audio Float b24 avg1000003 dur=%lld", static_cast<long long>(d)), t, d, 0, 0, A);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 1000003);
        for (i64 d : durs) type_buffer_row(fmt("audio PCM b4 avg1000003 dur=%lld", static_cast<long long>(d)), t, d, 0, 0, A);
        release_type(t);
    }
    for (int si = 0; si < 2; ++si)
        for (u32 b : {1u, 4u, 6u, 24u}) {
            const GuestAddr t = audio_type(subs[si].g, 48000, 2, 16, b, b * 48000);
            for (u32 a : aligns)
                for (i64 d : {i64{0}, i64{100000}})
                    type_buffer_row(fmt("audio %s b%u dur=%lld align=%u", subs[si].n, b, static_cast<long long>(d), a), t, d, 0, a, A);
            release_type(t);
        }
    {
        const u32 mins[] = {1, 1923, 1924, 1939, 1940, 1941, 1956, 5000};
        GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        for (u32 m : mins) {
            type_buffer_row(fmt("audio PCM b4 dur=100000 min=%u", m), t, 100000, m, 0, A);
            type_buffer_row(fmt("audio PCM b4 dur=100000 min=%u align=63", m), t, 100000, m, 63, A);
            type_buffer_row(fmt("audio PCM b4 dur=0 min=%u", m), t, 0, m, 0, A);
        }
        release_type(t);
        t = audio_type(&MFAudioFormat_Float, 44100, 6, 32, 24, 1058400);
        for (u32 m : mins) type_buffer_row(fmt("audio Float b24 dur=0 min=%u", m), t, 0, m, 0, A);
        release_type(t);
    }
    {
        GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 0);
        type_buffer_row("audio PCM b4 no avg dur=100000", t, 100000, 0, 0, A);
        type_buffer_row("audio PCM b4 no avg dur=0", t, 0, 0, 0, A);
        type_buffer_row("audio PCM b4 no avg dur=100000 min=500", t, 100000, 500, 0, A);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 0, 0, 0, 4, 192000);
        type_buffer_row("audio PCM b4 avg only dur=100000", t, 100000, 0, 0, A);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 0, 192000);
        type_buffer_row("audio PCM no block dur=0", t, 0, 0, 0, A);
        type_buffer_row("audio PCM no block dur=100000 min=500", t, 100000, 500, 0, A);
        type_buffer_row("audio PCM no block dur=100000 align=63", t, 100000, 0, 63, A);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        type_buffer_row("audio PCM b4 dur=-1", t, -1, 0, 0, A);
        type_buffer_row("audio PCM b4 dur=-100000", t, -100000, 0, 0, A);
        type_buffer_row("audio PCM b4 dur=2^40", t, i64{1} << 40, 0, 0, A);
        const i64 big[] = {2147483647ll, 4294967296ll, 100000000000ll, 223000000000ll, 224000000000ll, 300000000000ll,
                           1000000000000ll, 0x7FFFFFFFFFFFFFFFll};
        for (i64 b : big) type_buffer_row(fmt("audio PCM b4 avg192000 dur=%lld", static_cast<long long>(b)), t, b, 0, 0, A);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 1, 8, 1, 1);
        for (i64 b : big) type_buffer_row(fmt("audio PCM b1 avg1 dur=%lld", static_cast<long long>(b)), t, b, 0, 0, A);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 0xFFFFFFFFu);
        for (i64 b : big) type_buffer_row(fmt("audio PCM b4 avgmax dur=%lld", static_cast<long long>(b)), t, b, 0, 0, A);
        type_buffer_row("audio PCM b4 avgmax dur=10000000", t, 10000000, 0, 0, A);
        type_buffer_row("audio PCM b4 avgmax dur=20000000", t, 20000000, 0, 0, A);
        release_type(t);
    }
    compare(r, "Buffer from type audio grid");
    mgr.services().heap_alloc = real_alloc;
    mgr.services().heap_free = real_free;
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(MfBufferFromTypeTest, VideoGridMatchesRecording) {
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    auto real_alloc = mgr.services().heap_alloc;
    auto real_free = mgr.services().heap_free;
    mgr.services().heap_alloc = [&](u64 size, u32 align) -> GuestAddr {
        return size > HEAP_SIZE ? GuestAddr{0x80000000u} : real_alloc(size, align);
    };
    mgr.services().heap_free = [&](GuestAddr p) { if (p != 0x80000000u) real_free(p); };
    struct Sub { MfGuid g; const char* n; };
    const Sub subs[] = {
        {base_with(kFourccNV12), "NV12"}, {base_with(kFourccYUY2), "YUY2"}, {MFVideoFormat_RGB32, "RGB32"},
        {MFVideoFormat_RGB24, "RGB24"}, {MFVideoFormat_RGB565, "RGB565"}, {base_with(kFourccP010), "P010"},
        {base_with(kFourccI420), "I420"}, {base_with(kFourccAYUV), "AYUV"}, {MFVideoFormat_ARGB32, "ARGB32"},
        {MFVideoFormat_RGB8, "RGB8"}, {base_with(kFourccNV11), "NV11"}, {base_with(kFourccY210), "Y210"},
        {MFVideoFormat_A2R10G10B10, "A2R10G10B10"}, {base_with(kD3dfmtL8), "L8"}, {base_with(kD3dfmtD16), "D16"},
    };
    const u32 sizes[][2] = {{176, 144}, {175, 143}, {64, 48}, {1, 1}};
    const Style A = Style::Addenda;
    for (const Sub& s : subs)
        for (const auto& z : sizes) {
            const GuestAddr t = video_type(&s.g, z[0], z[1]);
            u32 img = 0;
            i32 stride = 0;
            const u32 h1 = mf_calculate_image_size(true, s.g.data1, z[0], z[1], &img);
            const u32 h2 = mf_get_stride_for_bitmap_info_header(s.g.data1, z[0], &stride);
            const std::string b = fmt("video %s %ux%u", s.n, z[0], z[1]);
            put(fmt("%s image -> %08x %u stride=%08x %d", b.c_str(), h1, img, h2, stride));
            type_buffer_row(b, t, 0, 0, 0, A);
            type_buffer_row(b + " min=1", t, 0, 1, 0, A);
            type_buffer_row(b + " min=image+1", t, 0, img + 1, 0, A);
            type_buffer_row(b + " min=1000000", t, 0, 1000000, 0, A);
            st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, static_cast<u32>(-stride));
            type_buffer_row(b + " stride=-bmp", t, 0, 0, 0, A);
            st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, static_cast<u32>(stride * 2));
            type_buffer_row(b + " stride=2bmp", t, 0, 0, 0, A);
            st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, static_cast<u32>(-stride * 2));
            type_buffer_row(b + " stride=-2bmp", t, 0, 0, 0, A);
            st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, 0);
            type_buffer_row(b + " stride=0", t, 0, 0, 0, A);
            release_type(t);
        }
    {
        const MfGuid h264 = base_with(fcc("H264")), nv12 = base_with(kFourccNV12);
        GuestAddr t = video_type(&h264, 176, 144);
        type_buffer_row("video H264 176x144 min=1", t, 0, 1, 0, A);
        type_buffer_row("video H264 176x144 dur=333667", t, 333667, 0, 0, A);
        type_buffer_row("video H264 176x144 min=5000 align=255", t, 0, 5000, 255, A);
        release_type(t);
        t = video_type(&h264, 0, 0);
        type_buffer_row("video H264 no size", t, 0, 0, 0, A);
        type_buffer_row("video H264 no size min=5000", t, 0, 5000, 0, A);
        release_type(t);
        t = video_type(&nv12, 0, 0);
        type_buffer_row("video NV12 no size", t, 0, 0, 0, A);
        type_buffer_row("video NV12 no size min=5000", t, 0, 5000, 0, A);
        release_type(t);
        t = video_type(nullptr, 176, 144);
        type_buffer_row("video no subtype 176x144 min=5000", t, 0, 5000, 0, A);
        release_type(t);
        t = video_type(&nv12, 176, 144);
        st(t).set_u32(marshaler, MF_MT_SAMPLE_SIZE, 50000);
        type_buffer_row("video NV12 176x144 sample size 50000", t, 0, 0, 0, A);
        release_type(t);
        t = video_type(&MFVideoFormat_RGB32, 0x10000, 0x10000);
        type_buffer_row("video RGB32 65536x65536", t, 0, 0, 0, A);
        release_type(t);
    }
    {
        const MfGuid binary = MFMediaType_Binary;
        const MfGuid script = MFMediaType_Script;
        const GuestAddr t = new_type();
        st(t).set_guid(marshaler, MF_MT_MAJOR_TYPE, binary);
        type_buffer_row("Binary min=0", t, 0, 0, 0, A);
        type_buffer_row("Binary min=1000 align=63", t, 0, 1000, 63, A);
        type_buffer_row("Binary min=1000 dur=100000", t, 100000, 1000, 0, A);
        st(t).set_guid(marshaler, MF_MT_MAJOR_TYPE, script);
        type_buffer_row("Script min=1000", t, 0, 1000, 0, A);
        release_type(t);
    }
    {
        const MfGuid nv12 = base_with(kFourccNV12), h264 = base_with(fcc("H264"));
        const MfGuid binary = MFMediaType_Binary;
        const i64 ds[] = {-1, 36000000000ll, 36000000001ll};
        GuestAddr ts[4] = {audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000), video_type(&nv12, 176, 144),
                           video_type(&h264, 176, 144), new_type()};
        st(ts[3]).set_guid(marshaler, MF_MT_MAJOR_TYPE, binary);
        const char* tn[4] = {"audio PCM b4", "video NV12 176x144", "video H264 176x144 min=1000", "Binary min=1000"};
        for (int i = 0; i < 4; ++i) {
            for (i64 d : ds)
                type_buffer_row(fmt("%s dur=%lld", tn[i], static_cast<long long>(d)), ts[i], d, i >= 2 ? 1000 : 0, 0, A);
            release_type(ts[i]);
        }
    }
    {
        const GuestAddr po = out_ptr();
        const u32 h_ = mgr.buffers().create_from_media_type(marshaler, 0, 0, 100, 0, po);
        put(fmt("MFCreateMediaBufferFromMediaType(NULL type) -> %08x", h_));
    }
    compare(r, "Buffer from type video grid");
    mgr.services().heap_alloc = real_alloc;
    mgr.services().heap_free = real_free;
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(MfBufferFromTypeTest, PlatformAndCoreRowsMatchRecording) {
    {
        // mf_platform_probe "Buffer addenda": the from-type rows (first 36).
        const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
        const Style P = Style::Platform;
        const i64 durs[] = {0, 1, 10000, 100000, 10000000};
        GuestAddr t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        for (i64 d : durs) type_buffer_row(fmt("audio PCM 48k/2/16 b4 dur=%lld", static_cast<long long>(d)), t, d, 0, 0, P);
        type_buffer_row("audio PCM 48k/2/16 b4 dur=100000 min=1000", t, 100000, 1000, 0, P);
        type_buffer_row("audio PCM 48k/2/16 b4 dur=100000 min=3000", t, 100000, 3000, 0, P);
        type_buffer_row("audio PCM 48k/2/16 b4 dur=100000 align=63", t, 100000, 0, 63, P);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 44100, 1, 8, 1, 44100);
        for (i64 d : durs) type_buffer_row(fmt("audio PCM 44.1k/1/8 b1 dur=%lld", static_cast<long long>(d)), t, d, 0, 0, P);
        release_type(t);
        t = audio_type(&MFAudioFormat_Float, 44100, 6, 32, 24, 1058400);
        for (i64 d : durs) type_buffer_row(fmt("audio Float 44.1k/6/32 b24 dur=%lld", static_cast<long long>(d)), t, d, 0, 0, P);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 0, 192000);
        type_buffer_row("audio PCM no block align dur=100000", t, 100000, 0, 0, P);
        release_type(t);
        t = audio_type(&MFAudioFormat_AAC, 48000, 2, 0, 1, 16000);
        type_buffer_row("audio AAC b1 avg16000 dur=100000", t, 100000, 0, 0, P);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 0, 0, 0, 0, 0);
        type_buffer_row("audio PCM no fields dur=100000", t, 100000, 0, 0, P);
        release_type(t);
        const MfGuid nv12 = base_with(kFourccNV12), h264 = base_with(fcc("H264"));
        t = video_type(&nv12, 176, 144);
        type_buffer_row("video NV12 176x144 min 100", t, 0, 100, 0, P);
        type_buffer_row("video NV12 176x144 min 38016", t, 0, 38016, 0, P);
        type_buffer_row("video NV12 176x144 min 38017", t, 0, 38017, 0, P);
        type_buffer_row("video NV12 176x144 align 255", t, 0, 0, 255, P);
        type_buffer_row("video NV12 176x144 dur 333667", t, 333667, 0, 0, P);
        st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, 176);
        type_buffer_row("video NV12 176x144 stride 176", t, 0, 0, 0, P);
        st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, static_cast<u32>(-192));
        type_buffer_row("video NV12 176x144 stride -192", t, 0, 0, 0, P);
        release_type(t);
        t = video_type(&MFVideoFormat_RGB32, 64, 48);
        type_buffer_row("video RGB32 64x48 no stride", t, 0, 0, 0, P);
        st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, static_cast<u32>(-256));
        type_buffer_row("video RGB32 64x48 stride -256", t, 0, 0, 0, P);
        st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, 256);
        type_buffer_row("video RGB32 64x48 stride 256", t, 0, 0, 0, P);
        release_type(t);
        t = video_type(&h264, 176, 144);
        type_buffer_row("video H264 176x144", t, 0, 0, 0, P);
        type_buffer_row("video H264 176x144 min 5000", t, 0, 5000, 0, P);
        release_type(t);
        t = video_type(nullptr, 176, 144);
        type_buffer_row("video no subtype 176x144", t, 0, 0, 0, P);
        release_type(t);
        t = new_type();
        type_buffer_row("type with no major", t, 0, 1000, 0, P);
        st(t).set_guid(marshaler, MF_MT_MAJOR_TYPE,
                       MFMediaType_Binary);
        type_buffer_row("type Binary min 1000", t, 0, 1000, 0, P);
        release_type(t);
        compare(r, "Buffer addenda", 0, 36);
    }
    {
        // mf_core_probe "MFCreateMediaBufferFromMediaType" (probe_from_type).
        const Recording r = Recording::load("mf_core_probe", is64 ? 64 : 32);
        const Style P = Style::Platform;
        const MfGuid nv12 = base_with(kFourccNV12);
        GuestAddr t = video_type(&nv12, 176, 144);
        type_buffer_row("video NV12 176x144 no stride", t, 0, 0, 0, P);
        st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, 256);
        type_buffer_row("video NV12 176x144 stride 256", t, 0, 0, 0, P);
        st(t).set_u32(marshaler, MF_MT_DEFAULT_STRIDE, static_cast<u32>(-176));
        type_buffer_row("video NV12 176x144 stride -176", t, 0, 0, 0, P);
        type_buffer_row("video NV12 176x144 min 1000000", t, 0, 1000000, 0, P);
        st(t).erase(marshaler, MF_MT_FRAME_SIZE);
        type_buffer_row("video NV12 no frame size", t, 0, 0, 0, P);
        release_type(t);
        t = audio_type(&MFAudioFormat_PCM, 48000, 2, 16, 4, 192000);
        for (i64 d : {i64{0}, i64{100000}})
            for (u32 m : {0u, 100000u})
                for (u32 a : {0u, 16u})
                    type_buffer_row(fmt("audio PCM 48k/2/16 dur=%lld min=%u align=%u", static_cast<long long>(d), m, a), t, d, m, a, P);
        st(t).erase(marshaler, MF_MT_AUDIO_AVG_BYTES_PER_SECOND);
        type_buffer_row("audio PCM no avg bytes dur=100000", t, 100000, 0, 0, P);
        release_type(t);
        type_buffer_row("NULL type", 0, 0, 0, 0, P);
        compare(r, "MFCreateMediaBufferFromMediaType");
    }
    EXPECT_EQ(mgr.live_object_count(), baseline_objects);
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(MfBufferFromTypeTest, TwoDAddendaMatchRecording) {
    // mf_m1_addenda_probe "2D buffer addenda" (the grid; the huge-surface
    // rows are replayed by Mf2DTest.HugeSurfaceMatchesRecording).
    const Recording r = Recording::load("mf_m1_addenda_probe", is64 ? 64 : 32);
    struct F { u32 f; const char* n; };
    const F fs[] = {{kD3dfmtP8, "RGB8"}, {kFourccNV11, "NV11"}, {kFourccAYUV, "AYUV"}, {kFourccY210, "Y210"},
                    {kD3dfmtA2B10G10R10, "A2R10G10B10"}};
    const u32 sizes[][2] = {{64, 64}, {63, 31}, {176, 144}, {1, 1}, {2, 2}};
    usize rows = 0;
    for (const F& f : fs) {
        put(fmt("fourcc %s = %u", f.n, f.f));
        for (const auto& z : sizes)
            for (int bu = 0; bu < 2; ++bu) {
                const std::string name = fmt("2d %s %ux%u bu=%d", f.n, z[0], z[1], bu);
                const GuestAddr po = out_ptr();
                const u32 h_ = mgr.buffers().create_2d(marshaler, z[0], z[1], f.f, bu != 0, po);
                if (h_ != S_OK_HR) {
                    put(fmt("%s -> %08x", name.c_str(), h_));
                } else {
                    const GuestAddr mb = static_cast<GuestAddr>(rd_ptr(po));
                    auto [qh, b2] = qi(MfIface::MediaBuffer, mb, MfObjectTable::iid(MfIface::Buffer2D));
                    EXPECT_EQ(qh, S_OK_HR);
                    const u32 max = out32(MfIface::MediaBuffer, mb, GetMaxLength).second;
                    const u32 contig = out32(MfIface::Buffer2D2, b2, GetContiguousLength).second;
                    const u32 isc = out32(MfIface::Buffer2D2, b2, IsContiguousFormat).second;
                    const GuestAddr ps = out_ptr(), pp = alloc(4);
                    const u32 hl = hr(MfIface::Buffer2D2, b2, Lock2D, {ps, pp});
                    if (hl == S_OK_HR) EXPECT_EQ(hr(MfIface::Buffer2D2, b2, Unlock2D), S_OK_HR);
                    u32 plane = 0;
                    const u32 hp = mf_get_plane_size(f.f, z[0], z[1], &plane);
                    put(fmt("%s -> %08x max=%u contig=%u iscontig=%u lock2d=%08x pitch=%d plane=%08x %u", name.c_str(), h_,
                            max, contig, isc, hl, static_cast<i32>(rd32(pp)), hp, plane));
                    (void)release(MfIface::Buffer2D2, b2);
                    EXPECT_EQ(release(MfIface::MediaBuffer, mb), 0u);
                }
                ++rows;
                if (bu) continue;
                i32 stride = 0;
                const u32 hs = mf_get_stride_for_bitmap_info_header(f.f, z[0], &stride);
                put(fmt("stride %s %u -> %08x %d", f.n, z[0], hs, stride));
            }
    }
    compare(r, "2D buffer addenda", 0, 5 * (1 + 5 * 3));
    EXPECT_EQ(rows, 50u);
    EXPECT_TRUE(heap_live.empty());
}

TEST_P(MfBufferFromTypeTest, AddendaImageSizesMatchRecording) {
    // mf_platform_probe "Buffer addenda": MFCalculateImageSize of the
    // FourCCs only that recording sized (RGB8, NV11 now in the table).
    const Recording r = Recording::load("mf_platform_probe", is64 ? 64 : 32);
    for (const auto& [name, f] : {std::pair{"RGB8", kD3dfmtP8}, std::pair{"NV11", kFourccNV11}}) {
        u32 v = 0xCCCCCCCCu;
        const Row row = r.row(std::string("MFCalculateImageSize ") + name + " 64x64");
        EXPECT_EQ(mf_calculate_image_size(true, f, 64, 64, &v), row.hr) << name;
        EXPECT_EQ(std::to_string(v), row.rest) << name;
    }
}

INSTANTIATE_TEST_SUITE_P(, MfBufferFromTypeTest, ::testing::Bool(), bits_name);

} // namespace

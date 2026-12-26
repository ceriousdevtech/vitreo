// SPDX-License-Identifier: LGPL-2.1-only
//
// The Source Reader route an application uses, every call through the modules
// production registers (create_media_foundation_modules) by (dll, export) and
// through the objects' vtable slots, replayed against
// tests/oracle_data/mf_m7_probe{64,32}.expected "== M7 source reader":
// MFStartup, MFCreateAttributes, MFCreateSourceResolver ->
// CreateObjectFromURL(av.mp4) -> MFCreateSourceReaderFromMediaSource ->
// SetCurrentMediaType(MFCreateMediaType RGB32 / NV12) -> ReadSample to the
// end of the stream, MFGetService on the reader, MFGetSystemTime, MFShutdown.
#include "mf_reader_harness.hpp"

#include "winapi/media/mf_bring_up.hpp"
#include "winapi/media/mf_modules.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"

#include <chrono>
#include <map>
#include <thread>
#include <tuple>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

constexpr u32 kMfVersion = 0x20070;
constexpr u32 kResolutionMediaSource = 0x1;  // MF_RESOLUTION_MEDIASOURCE
// IMFSample slots (mfobjects.h: IMFAttributes' 33, then the sample's own).
constexpr u32 kSampleDuration = 37, kBufferCount = 39, kTotalLength = 45;
// IID_IMFMediaSource (mfidl.h).
constexpr MfGuid kIidIMFMediaSource = mf_guid(0x279a808d, 0xaec7, 0x40c8, 0x9c, 0x6b, 0xa6, 0xb4, 0x92, 0xc7, 0x8a, 0x66);

class MfM7Routes : public MfReaderFixture {
protected:
    void SetUp() override {
        MfReaderFixture::SetUp();
        const auto& b = mediatest::container("av.mp4").bytes;
        FILE* fp = std::fopen((root + "/av.mp4").c_str(), "wb");
        ASSERT_NE(fp, nullptr);
        std::fwrite(b.data(), 1, b.size(), fp);
        std::fclose(fp);
    }
    void load_modules(bool ws8) {
        modules.clear();
        for (auto& mod : create_media_foundation_modules(mgr, ws8)) modules[mod.dll] = std::move(mod.exports);
        bring_up_media_foundation(mgr, *mgr.services().registry, ws8);
    }
    u64 call(const std::string& dll, const std::string& name, const std::vector<u64>& args) {
        auto it = modules.find(dll);
        if (it == modules.end()) {
            ADD_FAILURE() << "no module " << dll;
            return 0xDEADBEEF;
        }
        for (auto& e : it->second.entries) {
            if (e.name != name) continue;
            place_args_on(cpu, args);
            e.handler(marshaler);
            return is64 ? cpu.gpr.rax : (cpu.gpr.rax & 0xFFFFFFFFu);
        }
        ADD_FAILURE() << "no export " << dll << "!" << name;
        return 0xDEADBEEF;
    }
    u32 call32(const std::string& dll, const std::string& name, const std::vector<u64>& args) {
        return static_cast<u32>(call(dll, name, args));
    }
    u32 slot(GuestAddr obj, u32 s, std::vector<u64> args) {
        args.insert(args.begin(), obj);
        return mgr.runtime().call(marshaler, obj, s, args.data(), args.size());
    }

    /// The probe's m7_reader: attributes (with video processing when
    /// @p vp), resolver, source, reader, SetCurrentMediaType. Lines in the
    /// probe's notation.
    GuestAddr reader(const std::string& tag, const MfGuid& sub, bool vp, std::vector<std::string>& out) {
        const GuestAddr pa = out_ptr();
        out.push_back(sfmt("%s MFCreateAttributes(1) -> %08x", tag.c_str(), call32("mfplat.dll", "MFCreateAttributes", {pa, 1})));
        const GuestAddr a = static_cast<GuestAddr>(rd_ptr(pa));
        if (vp) {
            auto obj = mgr.table().find_as<MfAttributeObject>(a);
            obj->attrs.set(marshaler, u32_item(mfsrc::MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, 1));
            out.push_back(sfmt("%s SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, 1) -> 00000000", tag.c_str()));
        }
        const GuestAddr pres = out_ptr();
        out.push_back(sfmt("%s MFCreateSourceResolver -> %08x", tag.c_str(), call32("mfplat.dll", "MFCreateSourceResolver", {pres})));
        const GuestAddr res = static_cast<GuestAddr>(rd_ptr(pres));
        const GuestAddr ptype = alloc(4), pobj = out_ptr();
        fill(ptype, 4, 0xCC);
        const u32 h = slot(res, 3, {put_wstr(u"C:\\av.mp4"), kResolutionMediaSource, 0, ptype, pobj});
        out.push_back(sfmt("%s CreateObjectFromURL(av.mp4) -> %08x type=%d", tag.c_str(), h, static_cast<int>(rd32(ptype))));
        const GuestAddr src = static_cast<GuestAddr>(rd_ptr(pobj));
        (void)mgr.runtime().release(marshaler, res);
        const GuestAddr pr = out_ptr();
        const u32 hc = call32("mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource", {src, a, pr});
        const GuestAddr r = static_cast<GuestAddr>(rd_ptr(pr));
        out.push_back(sfmt("%s MFCreateSourceReaderFromMediaSource -> %08x %s", tag.c_str(), hc, r ? "set" : "null"));
        (void)mgr.runtime().release(marshaler, src);
        (void)mgr.runtime().release(marshaler, a);
        const GuestAddr pt = out_ptr();
        EXPECT_EQ(call32("mfplat.dll", "MFCreateMediaType", {pt}), 0u);
        const GuestAddr t = static_cast<GuestAddr>(rd_ptr(pt));
        auto tobj = mgr.table().find_as<MfMediaTypeObject>(t);
        tobj->attrs.set_guid(marshaler, mfguid::MF_MT_MAJOR_TYPE, mfguid::MFMediaType_Video);
        tobj->attrs.set_guid(marshaler, mfguid::MF_MT_SUBTYPE, sub);
        out.push_back(sfmt("%s SetCurrentMediaType(FIRST_VIDEO, %s major+subtype) -> %08x", tag.c_str(),
                           reader_guid_name(sub).c_str(), rcall(r, rs::SetCurrentMediaType, {rs::kFirstVideo, 0, t})));
        (void)mgr.runtime().release(marshaler, t);
        return r;
    }
    void read_to_end(const std::string& tag, GuestAddr r, std::vector<std::string>& out) {
        int count = 0;
        for (int k = 0; k < 400; ++k) {
            Read x = read(r, rs::kFirstVideo);
            if (x.hr != 0) {
                out.push_back(sfmt("%s ReadSample %d -> %08x", tag.c_str(), k, x.hr));
                break;
            }
            if (x.sample) {
                const GuestAddr pd = alloc(8), pb = alloc(4), pl = alloc(4);
                (void)slot(x.sample, kSampleDuration, {pd});
                (void)slot(x.sample, kBufferCount, {pb});
                (void)slot(x.sample, kTotalLength, {pl});
                out.push_back(sfmt("%s read %d: stream=%u flags=%s time=%lld duration=%lld buffers=%u length=%u", tag.c_str(), k,
                                   x.stream, flag_text(x.flags).c_str(), static_cast<long long>(x.ts),
                                   static_cast<long long>(rd64(pd)), rd32(pb), rd32(pl)));
                ++count;
                drop(x);
            } else {
                out.push_back(sfmt("%s read %d: stream=%u flags=%s time=%lld sample=null", tag.c_str(), k, x.stream,
                                   flag_text(x.flags).c_str(), static_cast<long long>(x.ts)));
            }
            if (x.flags & 0x2) break;
        }
        out.push_back(sfmt("%s samples=%d", tag.c_str(), count));
    }
    /// The recorded lines of "== M7 source reader" that start with @p tag
    /// (minus the current-type attribute dumps, owned by the M5 reader replays).
    std::vector<std::string> recorded(const std::string& tag) {
        std::vector<std::string> want;
        for (const auto& l : Recording::load("mf_m7_probe", is64 ? 64 : 32).section("M7 source reader"))
            if (l.rfind(tag + " ", 0) == 0 && l.find(" current video type ") == std::string::npos &&
                (tag != "RGB32" || l.rfind("RGB32 no video processing", 0) != 0))
                want.push_back(l);
        return want;
    }

    std::map<std::string, DllExports> modules;
};

TEST_P(MfM7Routes, SourceReaderToEndOfStream) {
    load_modules(true);
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    for (auto [tag, sub, vp] : {std::tuple{std::string("RGB32 no video processing"), mft::MFVideoFormat_RGB32, false},
                                std::tuple{std::string("RGB32"), mft::MFVideoFormat_RGB32, true},
                                std::tuple{std::string("NV12"), mft::MFVideoFormat_NV12, false}}) {
        SCOPED_TRACE(tag);
        std::vector<std::string> got;
        const GuestAddr r = reader(tag, sub, vp, got);
        ASSERT_NE(r, 0u);
        if (tag == "RGB32") {
            // MFGetService on the reader (mf.dll) and the reader's own service lookup.
            const GuestAddr po = out_ptr();
            const u32 hs = rcall(r, rs::GetServiceForStream, {rs::kMediaSource, put_guid(MfGuid{}), put_guid(kIidIMFMediaSource), po});
            const GuestAddr ms = static_cast<GuestAddr>(rd_ptr(po));
            EXPECT_EQ(hs, 0u);
            EXPECT_NE(ms, 0u);
            if (ms) (void)mgr.runtime().release(marshaler, ms);
            const GuestAddr po2 = out_ptr();
            EXPECT_EQ(call32("mf.dll", "MFGetService", {r, put_guid(MfGuid{}), put_guid(kIidIMFMediaSource), po2}),
                      Recording::load("mf_m7_probe", is64 ? 64 : 32).row("MFGetService(reader GUID_NULL / IMFMediaSource").hr);
            // The probe pre-set *ppv to NULL, so "null" is "nulled or untouched".
            EXPECT_TRUE(untouched_ptr(po2) || rd_ptr(po2) == 0);
        }
        read_to_end(tag, r, got);
        readers.erase(std::remove(readers.begin(), readers.end(), r), readers.end());
        got.push_back(sfmt("%s reader final Release -> 00000000 %u", tag.c_str(), release(MfIface::SourceReaderEx, r)));
        EXPECT_EQ(got, recorded(tag));
    }
    // MFGetSystemTime: increasing (recorded "increasing=1").
    auto now = [&] {
        (void)call("mfplat.dll", "MFGetSystemTime", {});
        return is64 ? static_cast<i64>(cpu.gpr.rax)
                    : static_cast<i64>((cpu.gpr.rdx << 32) | (cpu.gpr.rax & 0xFFFFFFFFu));  // MFTIME in EDX:EAX
    };
    const i64 a = now();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const i64 b = now();
    EXPECT_GT(b, a);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
}

// MFShutdown while an application still holds a reader
// over a running source and an async result (an app that forgets a
// reader), with an async result alive too. ReadSampleAfterShutdownRowsReplay
// pins Windows' answers; this test pins what the platform must never do:
// fault, hang, or leave a thread behind. The reader still releases to zero references and the
// fixture's TearDown joins every worker thread.
TEST_P(MfM7Routes, ShutdownWithLiveObjects) {
    load_modules(true);
    ASSERT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    std::vector<std::string> lines;
    const GuestAddr r = reader("NV12", mft::MFVideoFormat_NV12, false, lines);
    ASSERT_NE(r, 0u);
    Read first = read(r, rs::kFirstVideo);
    EXPECT_EQ(first.hr, 0u);
    drop(first);
    const GuestAddr pres = out_ptr();
    ASSERT_EQ(call32("mfplat.dll", "MFCreateAsyncResult", {0, 0, 0, pres}), 0u);
    const GuestAddr result = static_cast<GuestAddr>(rd_ptr(pres));
    ASSERT_NE(result, 0u);

    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
    EXPECT_FALSE(pending_av());

    // Calls on the live reader still return (bounded: the harness's waits
    // fail rather than hang), whatever the platform state.
    const auto t0 = std::chrono::steady_clock::now();
    for (int k = 0; k < 4; ++k) {
        Read x = read(r, rs::kFirstVideo);
        EXPECT_FALSE(pending_av());
        drop(x);
        if (x.hr != 0) break;
    }
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(10));
    EXPECT_EQ(release(MfIface::AsyncResult, result), 0u);
    readers.erase(std::remove(readers.begin(), readers.end(), r), readers.end());
    EXPECT_EQ(release(MfIface::SourceReaderEx, r), 0u);
    // A second platform start after the forgotten objects works as usual.
    EXPECT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0u);
    EXPECT_EQ(call32("mfplat.dll", "MFShutdown", {}), 0u);
}

// mf_m7_inventory_c_probe "c ..." after-shutdown rows (winoracle-gpu, both
// ABIs): MFShutdown with a reader alive leaves the reader working on
// Windows: ReadSample keeps delivering samples (S_OK, no flags),
// GetCurrentMediaType and Flush succeed, the reader releases to zero.
TEST_P(MfM7Routes, ReadSampleAfterShutdownRowsReplay) {
    load_modules(true);
    std::vector<std::string> want, got;
    for (const auto& l : Recording::load("mf_m7_inventory_c_probe", is64 ? 64 : 32).section("M7 inventory C")) {
        if (l.rfind("c ", 0) != 0 || l.rfind("c dxsurface", 0) == 0 || l.rfind("c wic", 0) == 0 || l.rfind("c WIC", 0) == 0 ||
            l.rfind("c d3d9", 0) == 0 || l.find(" current video type ") != std::string::npos)
            continue;
        want.push_back(l);
    }
    got.push_back(sfmt("c MFStartup -> %08x", call32("mfplat.dll", "MFStartup", {kMfVersion, 0})));
    const GuestAddr r = reader("c after-shutdown", mft::MFVideoFormat_RGB32, true, got);
    ASSERT_NE(r, 0u);
    Read first = read(r, rs::kFirstVideo);
    got.push_back(sfmt("c first ReadSample -> %08x sample=%s", first.hr, first.sample ? "set" : "null"));
    drop(first);
    got.push_back(sfmt("c MFShutdown with the reader alive -> %08x", call32("mfplat.dll", "MFShutdown", {})));
    for (const char* which : {"c ReadSample after MFShutdown", "c second ReadSample after MFShutdown"}) {
        Read x = read(r, rs::kFirstVideo);
        got.push_back(sfmt("%s -> %08x flags=%s sample=%s", which, x.hr, flag_text(x.flags).c_str(), x.sample ? "set" : "null"));
        drop(x);
    }
    const GuestAddr pt = out_ptr();
    const u32 hc = rcall(r, rs::GetCurrentMediaType, {rs::kFirstVideo, pt});
    got.push_back(sfmt("c GetCurrentMediaType after MFShutdown -> %08x", hc));
    if (hc == 0) (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(pt)));
    got.push_back(sfmt("c Flush after MFShutdown -> %08x", rcall(r, rs::Flush, {rs::kAll})));
    readers.erase(std::remove(readers.begin(), readers.end(), r), readers.end());
    got.push_back(sfmt("c reader Release after MFShutdown -> 00000000 %u", release(MfIface::SourceReaderEx, r)));
    EXPECT_EQ(got, want);
    EXPECT_FALSE(pending_av());
}

TEST_P(MfM7Routes, KillSwitchRoutesFailAsToday) {
    load_modules(false);
    EXPECT_EQ(call32("mfplat.dll", "MFStartup", {kMfVersion, 0}), 0x80004001u);
    EXPECT_EQ(modules.count("mf.dll"), 0u);
    const GuestAddr pr = out_ptr();
    EXPECT_EQ(call32("mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource", {0x1000, 0, pr}), 0x80004001u);
    EXPECT_TRUE(untouched_ptr(pr) || rd_ptr(pr) == 0);
}

INSTANTIATE_TEST_SUITE_P(Bitness, MfM7Routes, ::testing::Values(false, true),
                         [](const auto& i) { return i.param ? "x64" : "x86"; });

}  // namespace

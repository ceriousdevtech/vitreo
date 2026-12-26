// SPDX-License-Identifier: LGPL-2.1-only
// The staged mfreadwrite exports and the source / read-write / converter
// class factories, replayed against
// tests/oracle_data/mf_reader_probe{64,32}.expected "== Reader creation" and
// mf_m5_source_probe{64,32}.expected "== Class factories" (both ABIs).
#include "mf_reader_harness.hpp"
#include "winapi/media/mfreadwrite/mfreadwrite_exports.hpp"
#include "winapi/media/mfsrc/mf_source_exports.hpp"

#include <set>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;

namespace {

struct TableEntry {
    const char* dll;
    const char* name;
    u16 bytes;
};
#define HRESULT 0
#define BOOL 0
#define PTR 0
#define VOID 0
#define I64 0
#define MF_EXPORT(dll, name, bytes, kind) TableEntry{dll, name, bytes},
const TableEntry kTable[] = {
#include "winapi/media/mfplat/mf_export_table.inc"
};
#undef MF_EXPORT
#undef HRESULT
#undef BOOL
#undef PTR
#undef VOID
#undef I64

class MfReadWriteExports : public MfReaderFixture {
protected:
    void SetUp() override {
        MfReaderFixture::SetUp();
        rw = create_mfreadwrite_exports(mgr);
        for (const std::string f : {"v.mp4", "a.m4a", "av.mp4", "aac_lc48.aac", "mp3_44s.mp3", "garbage.bin"}) put(f, f);
        put("garbage.bin", "garbage_copy.mp4");
    }
    void put(const std::string& from, const std::string& to) {
        const auto& b = mediatest::container(from).bytes;
        FILE* fp = std::fopen((root + "/" + to).c_str(), "wb");
        ASSERT_NE(fp, nullptr);
        std::fwrite(b.data(), 1, b.size(), fp);
        std::fclose(fp);
    }
    GuestAddr path(const std::string& name) {
        std::u16string p = u"C:\\";
        for (char c : name) p.push_back(static_cast<char16_t>(c));
        return put_wstr(p);
    }
    u32 call_in(DllExports& t, const std::string& name, const std::vector<u64>& args) {
        for (auto& e : t.entries)
            if (e.name == name) {
                place_args_on(cpu, args);
                e.handler(marshaler);
                return static_cast<u32>(cpu.gpr.rax);
            }
        ADD_FAILURE() << "no export " << name;
        return 0xDEADBEEF;
    }
    /// MFCreateSourceReaderFromURL: the HRESULT; the reader released.
    u32 from_url(GuestAddr url, GuestAddr attributes, GuestAddr* keep = nullptr) {
        const GuestAddr out = out_ptr();
        const u32 h = call_in(rw, "MFCreateSourceReaderFromURL", {url, attributes, out});
        const GuestAddr r = static_cast<GuestAddr>(rd_ptr(out));
        EXPECT_TRUE(h == 0 ? r != 0 : r == 0) << "the [out] on failure is NULL";
        if (keep) *keep = r;
        else if (r) (void)release(MfIface::SourceReaderEx, r);
        return h;
    }
    u32 from_bs(GuestAddr bs, GuestAddr attributes) {
        const GuestAddr out = out_ptr();
        const u32 h = call_in(rw, "MFCreateSourceReaderFromByteStream", {bs, attributes, out});
        const GuestAddr r = static_cast<GuestAddr>(rd_ptr(out));
        if (r) (void)release(MfIface::SourceReaderEx, r);
        return h;
    }
    GuestAddr create_file(const std::string& name) {
        const GuestAddr po = out_ptr();
        if (mgr.byte_streams().create_file(marshaler, 1, 0, 0, path(name), po) != S_OK_HR) return 0;
        return static_cast<GuestAddr>(rd_ptr(po));
    }
    DllExports rw;
};

TEST_P(MfReadWriteExports, StdcallBytesMatchImportLibrary) {
    std::map<std::string, u16> lib;
    for (const auto& e : kTable) lib[std::string(e.dll) + "!" + e.name] = e.bytes;
    std::set<std::string> seen;
    for (const auto& e : rw.entries) {
        auto it = lib.find("mfreadwrite.dll!" + e.name);
        ASSERT_NE(it, lib.end()) << e.name << " is not an mfreadwrite.dll export";
        EXPECT_EQ(e.stdcall_bytes, it->second) << e.name;
        seen.insert(e.name);
    }
    EXPECT_EQ(seen, (std::set<std::string>{"MFCreateSourceReaderFromURL", "MFCreateSourceReaderFromByteStream",
                                           "MFCreateSourceReaderFromMediaSource"}));
}

// "== Reader creation". Deviation (decision 11): network schemes have no
// handler, so "http loopback port 9" answers MF_E_UNSUPPORTED_SCHEME
// (c00d36c3) where Windows connects and fails with c00d0035.
TEST_P(MfReadWriteExports, CreationRowsReplay) {
    const auto want = rec("mf_reader_probe").section("Reader creation");
    std::vector<std::string> out;
    for (const std::string f : {"v.mp4", "a.m4a", "av.mp4", "aac_lc48.aac", "mp3_44s.mp3", "garbage.bin", "missing.mp4"})
        out.push_back(sfmt("MFCreateSourceReaderFromURL(%s) -> %08x", f.c_str(), from_url(path(f), 0)));
    out.push_back(sfmt("MFCreateSourceReaderFromURL(garbage renamed .mp4) -> %08x", from_url(path("garbage_copy.mp4"), 0)));
    const u32 http = from_url(put_wstr(u"http://127.0.0.1:9/x.mp4"), 0);
    EXPECT_EQ(http, 0xC00D36C3u);
    out.push_back("MFCreateSourceReaderFromURL(http loopback port 9) -> c00d0035");  // the deviation above
    {
        const GuestAddr bs = create_file("av.mp4");
        out.push_back(sfmt("MFCreateFile(av.mp4) -> %08x", bs ? 0u : 0x80004005u));
        out.push_back(sfmt("MFCreateSourceReaderFromByteStream(av.mp4) -> %08x", from_bs(bs, 0)));
        // The probe sets it through the stream's IMFAttributes.
        auto a = mgr.table().find_as<MfByteStreamObject>(bs);
        EXPECT_NE(a, nullptr);
        if (a) {
            MfAttributeStore::Item it;
            it.key = mfsrc::MF_BYTESTREAM_CONTENT_TYPE;
            it.vt = kVtLpwstr;
            it.str = u"video/mp4";
            a->attrs.set(marshaler, it);
        }
        out.push_back(sfmt("MFCreateSourceReaderFromByteStream(av.mp4, CONTENT_TYPE video/mp4) -> %08x", from_bs(bs, 0)));
        (void)mgr.table().release(marshaler, bs);
        const GuestAddr g = create_file("garbage.bin");
        out.push_back(sfmt("MFCreateSourceReaderFromByteStream(garbage.bin) -> %08x", from_bs(g, 0)));
        (void)mgr.table().release(marshaler, g);
    }
    const std::pair<MfGuid, const char*> keys[] = {
        {mfsrc::MF_SOURCE_READER_DISABLE_DXVA, "DISABLE_DXVA"},
        {mfsrc::MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, "ENABLE_VIDEO_PROCESSING"},
        {mfsrc::MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, "ENABLE_ADVANCED_VIDEO_PROCESSING"},
        {mfsrc::MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, "ENABLE_HARDWARE_TRANSFORMS"},
        {mfsrc::MF_READWRITE_DISABLE_CONVERTERS, "DISABLE_CONVERTERS"},
        {mfsrc::MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, "DISCONNECT_MEDIASOURCE_ON_SHUTDOWN"},
        {mfsrc::MF_LOW_LATENCY, "MF_LOW_LATENCY"},
    };
    for (const auto& [k, n] : keys)
        out.push_back(sfmt("MFCreateSourceReaderFromURL(av.mp4, %s=1) -> %08x", n, from_url(path("av.mp4"), attrs({u32_item(k, 1)}))));
    const GuestAddr dxgi = make_fake({mfsrc::kIidIMFDXGIDeviceManager});
    out.push_back(sfmt("MFCreateSourceReaderFromURL(av.mp4, D3D_MANAGER) -> %08x",
                       from_url(path("av.mp4"), attrs({unk_item(mfsrc::MF_SOURCE_READER_D3D_MANAGER, dxgi)}))));
    out.push_back(sfmt("MFCreateSourceReaderFromURL(av.mp4, D3D_MANAGER + ENABLE_VIDEO_PROCESSING) -> %08x",
                       from_url(path("av.mp4"), attrs({unk_item(mfsrc::MF_SOURCE_READER_D3D_MANAGER, dxgi),
                                                       u32_item(mfsrc::MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, 1)}))));
    out.push_back(sfmt("MFCreateSourceReaderFromURL(av.mp4, ASYNC_CALLBACK=non-callback) -> %08x",
                       from_url(path("av.mp4"), attrs({unk_item(mfsrc::MF_SOURCE_READER_ASYNC_CALLBACK, attrs({}))}))));
    GuestAddr r = 0;
    ASSERT_EQ(from_url(path("av.mp4"), 0, &r), 0u);
    const std::pair<MfGuid, const char*> qis[] = {{mfsrc::kIidIMFSourceReaderEx, "IID_IMFSourceReaderEx"},
                                                  {mfsrc::kIidIMFMediaEventGenerator, "IID_IMFMediaEventGenerator"},
                                                  {mfsrc::kIidIMFAttributes, "IID_IMFAttributes"},
                                                  {mfsrc::kIidIMFGetService, "IID_IMFGetService"}};
    for (const auto& [iid, n] : qis) {
        auto [h, p] = qi(MfIface::SourceReaderEx, r, iid);
        out.push_back(sfmt("reader QI %s -> %08x", n, h));
        if (h == 0) (void)release(MfIface::SourceReaderEx, p);
    }
    (void)release(MfIface::SourceReaderEx, r);
    expect_section(out, want, "Reader creation");
}

TEST_P(MfReadWriteExports, NullArgumentsAndOutOnFailure) {
    EXPECT_EQ(call_in(rw, "MFCreateSourceReaderFromURL", {path("av.mp4"), 0, 0}), E_POINTER_HR);
    const GuestAddr out = out_ptr();
    EXPECT_EQ(call_in(rw, "MFCreateSourceReaderFromURL", {0, 0, out}), E_POINTER_HR);
    EXPECT_EQ(rd_ptr(out), 0u);
    EXPECT_EQ(call_in(rw, "MFCreateSourceReaderFromByteStream", {0, 0, out}), E_POINTER_HR);
    EXPECT_EQ(call_in(rw, "MFCreateSourceReaderFromMediaSource", {0, 0, out}), E_POINTER_HR);
    // FromMediaSource over a Vitreo source the caller keeps.
    Opened o = open("av.mp4");
    ASSERT_EQ(o.hr, 0u);
    const GuestAddr out2 = out_ptr();
    ASSERT_EQ(call_in(rw, "MFCreateSourceReaderFromMediaSource", {o.cell, 0, out2}), 0u);
    const GuestAddr r = static_cast<GuestAddr>(rd_ptr(out2));
    Read x = read(r, rs::kFirstAudio);
    EXPECT_EQ(x.hr, 0u);
    EXPECT_EQ(x.ts, 0);
    drop(x);
    (void)release(MfIface::SourceReaderEx, r);
    (void)o.src->shutdown(marshaler);
    (void)mgr.table().release(marshaler, o.cell);
}

// "== Class factories" (mf_m5_source_probe). Deviation (R5): Vitreo has no
// sink writer, so CLSID_MFSinkWriter is refused with E_NOTIMPL where
// Windows creates one ("CreateInstanceFromURL(CLSID_MFSinkWriter, out.mp4)
// -> 00000000").
TEST_P(MfReadWriteExports, ClassFactoryRowsReplay) {
    const auto want = rec("mf_m5_source_probe").section("Class factories");
    auto row_of = [&](const std::string& prefix) {
        for (const auto& l : want)
            if (l.rfind(prefix, 0) == 0) return l;
        ADD_FAILURE() << "no row " << prefix;
        return std::string();
    };
    const GuestAddr pf = out_ptr();
    EXPECT_EQ(mf_source_class_factory(mgr, marshaler, mfsrc::kClsidMFSourceResolver, mfsrc::kIidIClassFactory, pf), 0x80040111u);
    EXPECT_EQ(rd_ptr(pf), 0u);
    ASSERT_EQ(mf_source_class_factory(mgr, marshaler, mfsrc::kClsidMFReadWriteClassFactory, mfsrc::kIidIClassFactory, pf), 0u);
    const GuestAddr cf = static_cast<GuestAddr>(rd_ptr(pf));
    const GuestAddr pfac = out_ptr();
    const u32 ch = hr(MfIface::ClassFactory, cf, 3, {0, put_guid(mfsrc::kIidIMFReadWriteClassFactory), pfac});
    EXPECT_EQ(sfmt("CoCreateInstance(CLSID_MFReadWriteClassFactory) -> %08x", ch), row_of("CoCreateInstance(CLSID_MFReadWriteClassFactory) ->"));
    EXPECT_EQ(hr(MfIface::ClassFactory, cf, 3, {cf, put_guid(mfsrc::kIidIMFReadWriteClassFactory), out_ptr()}), 0x80040110u);
    (void)release(MfIface::ClassFactory, cf);
    const GuestAddr f = static_cast<GuestAddr>(rd_ptr(pfac));
    ASSERT_NE(f, 0u);
    auto make = [&](u32 slot, const MfGuid& clsid, GuestAddr what, const MfGuid& iid) {
        const GuestAddr o = out_ptr();
        const u32 h = hr(MfIface::ReadWriteClassFactory, f, slot, {put_guid(clsid), what, 0, put_guid(iid), o});
        const GuestAddr p = static_cast<GuestAddr>(rd_ptr(o));
        if (h == 0 && p) (void)mgr.runtime().release(marshaler, p);
        return h;
    };
    EXPECT_EQ(sfmt("CreateInstanceFromURL(CLSID_MFSourceReader, av.mp4) -> %08x",
                   make(3, mfsrc::kClsidMFSourceReader, path("av.mp4"), mfsrc::kIidIMFSourceReader)),
              row_of("CreateInstanceFromURL(CLSID_MFSourceReader, av.mp4) ->"));
    EXPECT_EQ(make(3, mfsrc::kClsidMFSinkWriter, path("out.mp4"), MfGuid{}), E_NOTIMPL_HR);  // deviation above
    const GuestAddr bs = create_file("av.mp4");
    EXPECT_EQ(sfmt("CreateInstanceFromObject(CLSID_MFSourceReader, byte stream) -> %08x",
                   make(4, mfsrc::kClsidMFSourceReader, bs, mfsrc::kIidIMFSourceReader)),
              row_of("CreateInstanceFromObject(CLSID_MFSourceReader, byte stream) ->"));
    (void)mgr.table().release(marshaler, bs);
    Opened o = open("av.mp4");
    ASSERT_EQ(o.hr, 0u);
    EXPECT_EQ(sfmt("CreateInstanceFromObject(CLSID_MFSourceReader, media source) -> %08x",
                   make(4, mfsrc::kClsidMFSourceReader, o.cell, mfsrc::kIidIMFSourceReader)),
              row_of("CreateInstanceFromObject(CLSID_MFSourceReader, media source) ->"));
    (void)o.src->shutdown(marshaler);
    (void)mgr.table().release(marshaler, o.cell);
    const GuestAddr a = attrs({});
    EXPECT_EQ(sfmt("CreateInstanceFromObject(CLSID_MFSourceReader, attributes) -> %08x",
                   make(4, mfsrc::kClsidMFSourceReader, a, mfsrc::kIidIMFSourceReader)),
              row_of("CreateInstanceFromObject(CLSID_MFSourceReader, attributes) ->"));
    EXPECT_EQ(sfmt("CreateInstanceFromURL(CLSID_MFSourceResolver) -> %08x",
                   make(3, mfsrc::kClsidMFSourceResolver, path("av.mp4"), MfGuid{})),
              row_of("CreateInstanceFromURL(CLSID_MFSourceResolver) ->"));
    (void)release(MfIface::ReadWriteClassFactory, f);
    // The converters' classes (InprocServer32 msvproc / colorcnv / resampledmo):
    // an IClassFactory whose CreateInstance makes the MFT.
    for (const MfGuid& clsid : {mfsrc::kClsidVideoProcessorMFT, mfsrc::kClsidCColorConvertDMO, mfsrc::kClsidCResamplerMediaObject}) {
        const GuestAddr p = out_ptr();
        ASSERT_EQ(mf_source_class_factory(mgr, marshaler, clsid, mfsrc::kIidIClassFactory, p), 0u);
        const GuestAddr c = static_cast<GuestAddr>(rd_ptr(p));
        const GuestAddr t = out_ptr();
        EXPECT_EQ(hr(MfIface::ClassFactory, c, 3, {0, put_guid(mft::IID_IMFTransform), t}), 0u);
        EXPECT_NE(rd_ptr(t), 0u);
        (void)mgr.runtime().release(marshaler, static_cast<GuestAddr>(rd_ptr(t)));
        EXPECT_EQ(hr(MfIface::ClassFactory, c, 4, {1}), 0u);
        (void)release(MfIface::ClassFactory, c);
    }
}

INSTANTIATE_TEST_SUITE_P(, MfReadWriteExports, ::testing::Bool(), bits_name);

}  // namespace

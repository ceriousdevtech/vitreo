// SPDX-License-Identifier: LGPL-2.1-only
// The Source Reader in D3D11 mode (MF_SOURCE_READER_D3D_MANAGER) over
// FakeD3D11Bridge devices, replayed against tests/oracle_data/
// mf_m5_source_probe{64,32}.expected "== Reader D3D" (both ABIs), driven as
// tools/oracle_probe/mf_m5_reader_sections.c d3d_case does: av.mp4, the audio
// stream deselected, the first video stream set to NV12 / RGB32 / ARGB32, up to
// three reads, the first sample's texture description and the stream's
// transforms.
//
// What winoracle's adapter decides is replayed as recorded (which requests
// succeed, texture formats and sizes, usage, misc, subresource, flags, the
// listed transforms). Deviation: the recorded decoder textures carry
// bind=0x400 (the adapter's software decoder path); Vitreo's are the M4
// decoders' D3D11_BIND_DECODER (0x200) textures over the VideoToolbox
// surface. The four environment rows (D3D11CreateDevice, driver, feature
// level) describe winoracle's adapter and are not replayed. Learn-only until
// mf_m4_d3d_video_probe for the rest.
#include "fake_d3d11_bridge.hpp"
#include "mf_reader_harness.hpp"
#include "media/mf_test_media.hpp"

#include "winapi/media/mfplat/mf_dxgi_buffer.hpp"
#include "winapi/media/mfplat/mf_dxgi_exports.hpp"
#include "winapi/media/mfplat/mf_dxgi_manager.hpp"
#include "winapi/media/mft/mft_constants.hpp"

#include <fstream>

using namespace vitreo;
using namespace vitreo::winapi;
using namespace vitreo::winapi::mftest;
namespace dx = vitreo::winapi::mfdxgi;

namespace {

std::string hex8(u32 v) { return sfmt("%08x", v); }

class MfReaderD3D : public MfReaderFixture {
protected:
    void SetUp() override {
        MfReaderFixture::SetUp();
        mgr.runtime().staged_contracts = true;
        bridge = std::make_shared<FakeD3D11Bridge>(*this);
        mgr.services().d3d11 = bridge;
        dxe = create_mfplat_dxgi_exports(mgr);
        for (usize i = 0; i < dxe.entries.size(); ++i) dx_index[dxe.entries[i].name] = i;
        dev = bridge->make_device(1);
    }
    void TearDown() override {
        for (GuestAddr r : std::vector<GuestAddr>(readers)) release_reader(r);
        if (manager) (void)release(MfIface::DxgiDeviceManager, manager);
        mgr.dxgi().shutdown(marshaler);
        MfReaderFixture::TearDown();
    }
    u32 make_manager() {
        auto it = dx_index.find("MFCreateDXGIDeviceManager");
        const GuestAddr t = alloc(4), out = out_ptr();
        place_args_on(cpu, {t, out});
        dxe.entries[it->second].handler(marshaler);
        manager = static_cast<GuestAddr>(rd_ptr(out));
        return hr(MfIface::DxgiDeviceManager, manager, 7, {dev, rd32(t)});  // ResetDevice
    }
    static std::string sub_name(const MfGuid& g) {
        if (g == mfguid::MFVideoFormat_NV12) return "MFVideoFormat_NV12";
        if (g == mfguid::MFVideoFormat_RGB32) return "MFVideoFormat_RGB32";
        return "MFVideoFormat_ARGB32";
    }
    /// d3d_case.
    void d3d_case(std::vector<std::string>& out, const std::string& tag, bool advanced, bool optional, bool disable_dxva,
                  const MfGuid& sub) {
        std::vector<MfAttributeStore::Item> items = {unk_item(mfsrc::MF_SOURCE_READER_D3D_MANAGER, manager)};
        if (advanced) items.push_back(u32_item(mfsrc::MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, 1));
        if (optional) items.push_back(u32_item(mfsrc::MF_READWRITE_D3D_OPTIONAL, 1));
        if (disable_dxva) items.push_back(u32_item(mfsrc::MF_SOURCE_READER_DISABLE_DXVA, 1));
        const GuestAddr a = attrs(items);
        u32 h = 0;
        const GuestAddr r = open_reader("av.mp4", a, &h);
        const std::string pre = tag + " " + sub_name(sub);
        out.push_back(pre + " create -> " + hex8(h));
        if (r) {
            (void)rcall(r, rs::SetStreamSelection, {rs::kFirstAudio, 0});
            const u32 sh = set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, sub);
            out.push_back(pre + " SetCurrentMediaType -> " + hex8(sh));
            if (sh == 0) {
                Read x;
                for (int k = 0; k < 3 && !x.sample; ++k) {
                    x = read(r, rs::kFirstVideo);
                    if (x.hr & 0x80000000u) break;
                }
                if (x.sample) {
                    auto s = mgr.samples().find(x.sample);
                    auto b = s && !s->buffers().empty() ? mgr.table().find_as<MfDxgiBuffer>(s->buffers()[0]) : nullptr;
                    if (b) {
                        MfTextureDesc d{};
                        EXPECT_TRUE(bridge->texture_desc(b->texture(), d));
                        out.push_back(sfmt("%s first sample: dxgi format=%u %ux%u array=%u usage=%u bind=0x%x misc=0x%x sub=%u flags=%s",
                                           pre.c_str(), d.format, d.width, d.height, d.array_size, d.usage, d.bind_flags,
                                           d.misc_flags, b->subresource(), flag_text(x.flags).c_str()));
                    } else {
                        out.push_back(sfmt("%s first sample: system flags=%s", pre.c_str(), flag_text(x.flags).c_str()));
                    }
                    drop(x);
                } else {
                    out.push_back(pre + " first sample -> " + hex8(x.hr));
                }
                out.push_back(transforms_row(pre, r, rs::kFirstVideo, true));
            }
            release_reader(r);
        }
        (void)mgr.table().release(marshaler, a);
    }

    std::shared_ptr<FakeD3D11Bridge> bridge;
    DllExports dxe;
    std::map<std::string, usize> dx_index;
    GuestAddr dev{0}, manager{0};
};

TEST_P(MfReaderD3D, RowsReplay) {
    std::vector<std::string> got;
    got.push_back("ResetDevice -> " + hex8(make_manager()));
    for (const MfGuid& sub : {mfguid::MFVideoFormat_NV12, mfguid::MFVideoFormat_RGB32, mfguid::MFVideoFormat_ARGB32}) {
        d3d_case(got, "D3D_MANAGER+ADVANCED", true, false, false, sub);
        d3d_case(got, "D3D_MANAGER", false, false, false, sub);
        d3d_case(got, "D3D_MANAGER+D3D_OPTIONAL", false, true, false, sub);
        d3d_case(got, "D3D_MANAGER+DISABLE_DXVA", false, false, true, sub);
        d3d_case(got, "D3D_MANAGER+ADVANCED+DISABLE_DXVA", true, false, true, sub);
    }
    // The decoder-capable adapter's rows (mf_m7_gpu_probe "== M7 reader D3D",
    // winoracle-gpu; they replace mf_m5_source_probe's software-path rows).
    std::vector<std::string> want;
    for (std::string l : rec("mf_m7_gpu_probe").section("Reader D3D")) {
        // The adapter's environment rows: not replayed.
        if (l.rfind("D3D11CreateDevice", 0) == 0 || l.rfind("driver:", 0) == 0 || l.rfind("feature level:", 0) == 0) continue;
        want.push_back(l);
    }
    ASSERT_EQ(want.size(), 49u);  // ResetDevice and 48 case rows
    expect_section(got, want, "Reader D3D");
    // Every request went through D3D11 textures: the decoder's (zero copy or
    // copied) and, for RGB, the processor's GPU conversions.
    EXPECT_GT(bridge->calls.convert, 0u);
}

/// The decoder rows of mf_m7_reader_decoder_probe's m7_rdec_dump this
/// replays: MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT in its attributes, its output
/// stream attributes (count, MF_SA_D3D11_BINDFLAGS) and stream info.
std::vector<std::string> rdec_rows(const std::string& file, const std::string& tag) {
    std::vector<std::string> out;
    std::ifstream in(std::string(VITREO_ORACLE_PROBE_DIR) + "/" + file, std::ios::binary);
    EXPECT_TRUE(in.good()) << file;
    std::string l;
    while (std::getline(in, l)) {
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.rfind(tag + " ", 0) != 0) continue;
        if (l.find(" transform 1 ") != std::string::npos) continue;  // the processor: not replayed
        const bool keep = l.find(" create -> ") != std::string::npos || l.find(" SetCurrentMediaType -> ") != std::string::npos ||
                          l.find("first sample: ") != std::string::npos ||
                          l.find("attributes MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT") != std::string::npos ||
                          l.find("output stream attributes") != std::string::npos ||
                          l.find("output stream info") != std::string::npos;
        if (keep) out.push_back(l);
    }
    return out;
}

TEST_P(MfReaderD3D, DecoderAttributesAsWindowsReaderSetsThem) {
    // mf_m7_reader_decoder_probe (winoracle-gpu): before the first read the
    // decoder has neither attribute; after it MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT
    // = 6 (also without a manager) and, with a manager, MF_SA_D3D11_BINDFLAGS
    // = D3D11_BIND_VIDEO_ENCODER on its output stream; its NV12 texture is
    // then "array=24 usage=0 bind=0x600" (16 + 2 + 6 slices, DECODER |
    // VIDEO_ENCODER). With DISABLE_DXVA the decoder decodes in system memory
    // ("flags=0x7") and the reader copies into "array=1 usage=0 bind=0x400".
    ASSERT_EQ(make_manager(), S_OK_HR);
    struct Case {
        const char* tag;
        bool manager, disable_dxva, advanced;
    };
    for (const Case& c : {Case{"D3D_MANAGER", true, false, false}, Case{"D3D_MANAGER+DISABLE_DXVA", true, true, false},
                          Case{"D3D_MANAGER+ADVANCED", true, false, true}, Case{"no manager", false, false, false}}) {
        for (const MfGuid& sub : {mfguid::MFVideoFormat_NV12, mfguid::MFVideoFormat_RGB32}) {
            if (!c.manager && !(sub == mfguid::MFVideoFormat_NV12)) continue;
            const std::string pre = std::string(c.tag) + " " + sub_name(sub);
            SCOPED_TRACE(pre);
            std::vector<MfAttributeStore::Item> items;
            if (c.manager) items.push_back(unk_item(mfsrc::MF_SOURCE_READER_D3D_MANAGER, manager));
            if (c.advanced) items.push_back(u32_item(mfsrc::MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, 1));
            if (c.disable_dxva) items.push_back(u32_item(mfsrc::MF_SOURCE_READER_DISABLE_DXVA, 1));
            const GuestAddr a = attrs(items);
            u32 h = 0;
            const GuestAddr r = open_reader("av.mp4", a, &h);
            std::vector<std::string> got;
            got.push_back(pre + " create -> " + hex8(h));
            ASSERT_NE(r, 0u);
            (void)rcall(r, rs::SetStreamSelection, {rs::kFirstAudio, 0});
            const u32 sh = set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, sub);
            got.push_back(pre + " SetCurrentMediaType -> " + hex8(sh));
            const auto dump = [&](const std::string& when) {
                const GuestAddr pcat = alloc(16), pt = out_ptr();
                if (rcall(r, rs::GetTransformForStream, {rs::kFirstVideo, 0, pcat, pt}) != S_OK_HR) return;
                const GuestAddr t = static_cast<GuestAddr>(rd_ptr(pt));
                const std::string tp = pre + " " + when + " transform 0 ";
                const GuestAddr ao = out_ptr();
                if (mgr.runtime().call(marshaler, t, 8, std::vector<u64>{t, ao}.data(), 2) == S_OK_HR) {
                    const GuestAddr ta = static_cast<GuestAddr>(rd_ptr(ao));
                    if (auto v = mgr.table().find_as<MfAttributeObject>(ta)->attrs.get_u32(dx::MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT))
                        got.push_back(tp + "attributes MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT -> 00000000 u32=" + std::to_string(*v));
                    (void)mgr.runtime().release(marshaler, ta);
                }
                const GuestAddr so = out_ptr();
                if (mgr.runtime().call(marshaler, t, 10, std::vector<u64>{t, 0, so}.data(), 3) == S_OK_HR) {
                    const GuestAddr sa = static_cast<GuestAddr>(rd_ptr(so));
                    const auto& st = mgr.table().find_as<MfAttributeObject>(sa)->attrs;
                    got.push_back(tp + "output stream attributes count -> 00000000 " + std::to_string(st.count()));
                    if (auto v = st.get_u32(dx::MF_SA_D3D11_BINDFLAGS))
                        got.push_back(tp + "output stream attributes MF_SA_D3D11_BINDFLAGS -> 00000000 u32=" + std::to_string(*v));
                    (void)mgr.runtime().release(marshaler, sa);
                }
                const GuestAddr info = alloc(12);
                fill(info, 12, 0);
                const u32 ih = mgr.runtime().call(marshaler, t, 7, std::vector<u64>{t, 0, info}.data(), 3);
                got.push_back(tp + sfmt("output stream info -> %08x flags=0x%x size=%u align=%u", ih, rd32(info),
                                        rd32(info + 4), rd32(info + 8)));
                (void)mgr.runtime().release(marshaler, t);
            };
            if (sh == 0) {
                dump("before read");
                Read x;
                for (int k = 0; k < 3 && !x.sample; ++k) {
                    x = read(r, rs::kFirstVideo);
                    if (x.hr & 0x80000000u) break;
                }
                ASSERT_NE(x.sample, 0u);
                auto smp = mgr.samples().find(x.sample);
                auto b = smp && !smp->buffers().empty() ? mgr.table().find_as<MfDxgiBuffer>(smp->buffers()[0]) : nullptr;
                if (b) {
                    MfTextureDesc d{};
                    EXPECT_TRUE(bridge->texture_desc(b->texture(), d));
                    got.push_back(sfmt("%s first sample: format=%u %ux%u array=%u usage=%u bind=0x%x misc=0x%x sub=%u", pre.c_str(),
                                       d.format, d.width, d.height, d.array_size, d.usage, d.bind_flags, d.misc_flags,
                                       b->subresource()));
                    if (c.disable_dxva && d.format == dx::kDxgiFormatNV12) {
                        // The reader's copy holds the decoded picture (frame 0's barcode).
                        const auto& tex = bridge->texture(b->texture());
                        ASSERT_GE(tex.bytes.size(), usize{d.width} * d.height);
                        EXPECT_EQ(mediatest::read_barcode(tex.bytes.data(), d.width, d.width, false), 0);
                    }
                } else {
                    got.push_back(pre + " first sample: system");
                }
                drop(x);
                dump("after read");
            }
            release_reader(r);
            (void)mgr.table().release(marshaler, a);
            auto want = rdec_rows(std::string("mf_m7_reader_decoder_probe") + (is64 ? "64" : "32") + ".expected", pre);
            EXPECT_EQ(got, want);
        }
    }
}

// Learn-only until mf_m4_d3d_video_probe.
TEST_P(MfReaderD3D, ProcessorListedAndInD3DMode) {
    ASSERT_EQ(make_manager(), S_OK_HR);
    const GuestAddr a = attrs({unk_item(mfsrc::MF_SOURCE_READER_D3D_MANAGER, manager),
                               u32_item(mfsrc::MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, 1)});
    const GuestAddr r = open_reader("av.mp4", a);
    ASSERT_NE(r, 0u);
    ASSERT_EQ(set_type(r, rs::kFirstVideo, mfguid::MFMediaType_Video, mfguid::MFVideoFormat_RGB32), S_OK_HR);
    // GetTransformForStream(1): the processor, in D3D11 mode (provided samples).
    const GuestAddr pcat = alloc(16), pt = out_ptr();
    ASSERT_EQ(rcall(r, rs::GetTransformForStream, {rs::kFirstVideo, 1, pcat, pt}), S_OK_HR);
    MfGuid cat{};
    (void)MfAttributeStore::read_guid(marshaler, pcat, cat);
    EXPECT_EQ(cat, mft::MFT_CATEGORY_VIDEO_PROCESSOR);
    const GuestAddr vp = static_cast<GuestAddr>(rd_ptr(pt));
    const GuestAddr info = alloc(12);
    EXPECT_EQ(mgr.runtime().call(marshaler, vp, 7, std::vector<u64>{vp, 0, info}.data(), 3), S_OK_HR);
    EXPECT_EQ(rd32(info) & kMftOutputStreamProvidesSamples, kMftOutputStreamProvidesSamples);
    (void)mgr.runtime().release(marshaler, vp);
    release_reader(r);
    (void)mgr.table().release(marshaler, a);
}

INSTANTIATE_TEST_SUITE_P(, MfReaderD3D, ::testing::Bool(), bits_name);

}  // namespace

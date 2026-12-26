// SPDX-License-Identifier: LGPL-2.1-only
#include "winapi/media/mf_inproc_classes.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/media/evr/evr_class_factory.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mfplat/mf_transform_types.hpp"
#include "winapi/media/mfsrc/mf_source_exports.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include <vitreo/hresult.hpp>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline media {

namespace {

constexpr u32 kClassNotAvailable = 0x80040111u;  // CLASS_E_CLASSNOTAVAILABLE

constexpr std::wstring_view kClsidRoot = L"SOFTWARE\\Classes\\CLSID\\";

std::wstring inproc_key(const MfGuid& clsid) {
    return std::wstring(kClsidRoot) + mf_clsid_key_text(clsid) + L"\\InprocServer32";
}
std::wstring clsid_key(const MfGuid& clsid) { return std::wstring(kClsidRoot) + mf_clsid_key_text(clsid); }

std::u16string widen(std::string_view s) { return std::u16string(s.begin(), s.end()); }

MfRegistry::Value server_value(const MfInprocClass& c, bool wow32) {
    if (c.expand_sz)
        return MfRegistry::Value{kRegExpandSz, mf_reg_sz(u"%SystemRoot%\\System32\\" + widen(c.dll))};
    const std::u16string dir = wow32 ? u"C:\\Windows\\SysWOW64\\" : u"C:\\Windows\\System32\\";
    return MfRegistry::Value{kRegSz, mf_reg_sz(dir + widen(c.dll))};
}
MfRegistry::Value threading_value() { return MfRegistry::Value{kRegSz, mf_reg_sz(u"Both")}; }

bool same_value(const std::optional<MfRegistry::Value>& have, const MfRegistry::Value& want) {
    return have && have->reg_type == want.reg_type && have->data == want.data;
}

}  // namespace

std::wstring mf_clsid_key_text(const MfGuid& g) { return mft_guid_braced_text(g); }

const std::vector<MfInprocClass>& mf_inproc_classes() {
    // Recorded rows (mf_m7_probe "== M7 inproc servers"; the two evr.dll
    // extras from mf_m6_session_probe "== Class factories" and the same
    // registry read on winoracle). CLSID_EnhancedVideoRenderer is served by
    // evr.dll on Windows (the DirectShow EVR filter); Vitreo has no
    // DirectShow EVR filter, so it is neither seeded nor served.
    static const std::vector<MfInprocClass> k = {
        {mfsrc::kClsidMFReadWriteClassFactory, "mfreadwrite.dll", true},
        {mft::CLSID_VideoProcessorMFT, "msvproc.dll", true},
        {mft::CLSID_CColorConvertDMO, "colorcnv.dll", false},
        {mft::CLSID_CResamplerMediaObject, "resampledmo.dll", false},
        {mft::CLSID_CMSH264DecoderMFT, "msmpeg2vdec.dll", false},
        {mft::CLSID_MSAACDecMFT, "msauddecmft.dll", false},
        {mft::CLSID_CMSMPEGAudDecMFT, "msauddecmft.dll", false},
        {mft::CLSID_CMP3DecMediaObject, "mp3dmod.dll", false},
        {mfsession::CLSID_MFVideoMixer9, "evr.dll", false},
        {mfsession::CLSID_MFVideoPresenter9, "evr.dll", false},
        {mfsession::CLSID_EVRTearlessWindowPresenter9, "evr.dll", false},
        {mfsession::CLSID_EVRPlaybackPipelineOptimizer, "evr.dll", true},
    };
    return k;
}

const std::vector<MfServerDll>& mf_server_dlls() {
    static const std::vector<MfServerDll> k = {
        {"msvproc.dll", false},   {"colorcnv.dll", true}, {"resampledmo.dll", true},
        {"msmpeg2vdec.dll", true}, {"msauddecmft.dll", true}, {"mp3dmod.dll", true},
    };
    return k;
}

u32 mf_dll_get_class_object(MfPlatManager& mgr, std::string_view dll, Marshaler& m, GuestAddr rclsid, GuestAddr riid,
                            GuestAddr ppv) {
    if (dll == "evr.dll") return mf_evr_dll_get_class_object(mgr, m, rclsid, riid, ppv);
    if (ppv != 0) (void)m.write_ptr(ppv, 0);
    MfGuid clsid{}, iid{};
    if (rclsid == 0 || riid == 0 || ppv == 0 || !MfAttributeStore::read_guid(m, rclsid, clsid) ||
        !MfAttributeStore::read_guid(m, riid, iid))
        return hresult::E_INVALIDARG;
    const MfInprocClass* row = nullptr;
    for (const auto& c : mf_inproc_classes())
        if (c.clsid == clsid && dll == c.dll) row = &c;
    if (!row) return kClassNotAvailable;
    if (dll == "mfreadwrite.dll") return mf_source_class_factory(mgr, m, clsid, iid, ppv);
    return mf_host_transform_class_factory(mgr, m, clsid, iid, ppv);
}

u32 seed_inbox_com_classes(MfRegistry& reg) {
    for (bool wow32 : {false, true}) {
        for (const auto& c : mf_inproc_classes()) {
            const std::wstring key = inproc_key(c.clsid);
            u32 err = reg.set(key, L"", server_value(c, wow32), wow32);
            if (err == 0) err = reg.set(key, L"ThreadingModel", threading_value(), wow32);
            if (err != 0) return hresult_from_win32(err);
        }
    }
    return 0;
}

u32 unseed_inbox_com_classes(MfRegistry& reg) {
    for (bool wow32 : {false, true}) {
        for (const auto& c : mf_inproc_classes()) {
            const std::wstring key = inproc_key(c.clsid);
            if (!reg.key_exists(key, wow32)) continue;
            if (same_value(reg.query(key, L"", wow32), server_value(c, wow32))) (void)reg.delete_value(key, L"", wow32);
            if (same_value(reg.query(key, L"ThreadingModel", wow32), threading_value()))
                (void)reg.delete_value(key, L"ThreadingModel", wow32);
            // Keys the seed created are removed once nothing else is in them.
            if (reg.value_names(key, wow32).empty() && reg.subkeys(key, wow32).empty())
                (void)reg.delete_tree(key, wow32);
            const std::wstring parent = clsid_key(c.clsid);
            if (reg.key_exists(parent, wow32) && reg.value_names(parent, wow32).empty() &&
                reg.subkeys(parent, wow32).empty())
                (void)reg.delete_tree(parent, wow32);
        }
    }
    return 0;
}

}  // namespace vitreo::winapi::media

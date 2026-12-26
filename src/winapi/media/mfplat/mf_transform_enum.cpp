// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_transform_enum.hpp"

#include "winapi/media/mfplat/mf_activate.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <algorithm>
#include <cstring>

namespace vitreo::winapi::inline mfplat {

using namespace mft;

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_UNEXPECTED_HR = 0x8000FFFFu;
/// HRESULT_FROM_WIN32(ERROR_INVALID_FLAGS): recorded "MFTEnumEx(H264, flags
/// 0x80000000) -> 800703ec", "... 0x800 -> 800703ec".
constexpr u32 HR_INVALID_FLAGS = 0x800703ECu;
/// Every _MFT_ENUM_FLAG bit (mfapi.h, up to UNTRUSTED_STOREMFT 0x400).
constexpr u32 kDefinedFlags = 0x7FF;

bool is_decoder(const MfGuid& c) { return c == MFT_CATEGORY_VIDEO_DECODER || c == MFT_CATEGORY_AUDIO_DECODER; }
bool is_encoder(const MfGuid& c) { return c == MFT_CATEGORY_VIDEO_ENCODER || c == MFT_CATEGORY_AUDIO_ENCODER; }

std::optional<std::vector<u8>> luid_of(const MftRegistration& r) {
    if (r.attributes_blob.empty()) return std::nullopt;
    auto items = MfAttributeStore::parse_blob(r.attributes_blob);
    if (!items) return std::nullopt;
    for (const auto& it : *items) {
        if (it.key == MFT_ENUM_ADAPTER_LUID && it.vt == kVtBlob) return it.blob;
    }
    return std::nullopt;
}

bool model_matches(const MftRegistration& e, u32 query_model) {
    const u32 f = e.flags;
    u32 model = f == 0 ? kMftEnumSync : (f & (kMftEnumSync | kMftEnumAsync));
    if (e.source != MftSource::Local) model |= f & kMftEnumHardware;
    return (model & query_model) != 0;
}

/// Learn MFTEnum2 / MFTEnumEx "Hardware Codecs": a hardware codec may also be
/// registered under KSCATEGORY_DATADECOMPRESSOR (a decoder) or
/// KSCATEGORY_DATACOMPRESSOR (an encoder), and the HardwareMFT Enable* gate
/// applies there too.
bool gate_open(const MftRegistration& e, const MftHardwareGate& hw) {
    if ((e.flags & kMftEnumHardware) == 0) return true;
    if (is_decoder(e.category) || e.category == KSCATEGORY_DATADECOMPRESSOR) return hw.decoders;
    if (is_encoder(e.category) || e.category == KSCATEGORY_DATACOMPRESSOR) return hw.encoders;
    if (e.category == MFT_CATEGORY_VIDEO_PROCESSOR) return hw.video_processors;
    return true;
}

bool selected(const MftRegistration& e, const MftEnumQuery& q, u32 flags, u32 query_model, const MftHardwareGate& hw) {
    if (q.legacy_clsid_list) {
        if (e.source != MftSource::Persistent) return false;
        if (e.flags & (kMftEnumAsync | kMftEnumHardware | kMftEnumFieldOfUse)) return false;
        if (e.flags != 0 && (e.flags & kMftEnumSync) == 0) return false;
    } else {
        if (e.source == MftSource::Local && (flags & kMftEnumLocal) == 0) return false;
        if (!model_matches(e, query_model)) return false;
        if ((e.flags & kMftEnumFieldOfUse) && (flags & kMftEnumFieldOfUse) == 0) return false;
        if (!gate_open(e, hw)) return false;
        if (q.adapter_luid) {
            if ((e.flags & kMftEnumHardware) == 0) return false;
            auto l = luid_of(e);
            if (!l || *l != *q.adapter_luid) return false;
        }
    }
    const MftTypeInfo* in = q.input ? &*q.input : nullptr;
    const MftTypeInfo* out = q.output ? &*q.output : nullptr;
    return mft_type_matches(e.inputs, in) && mft_type_matches(e.outputs, out);
}

bool read_type(Marshaler& m, GuestAddr at, std::optional<MftTypeInfo>& out, u32& hr) {
    if (at == 0) return true;
    auto t = mft_read_guest_types(m, at, 1);
    if (t.hr != S_OK_HR) { hr = t.hr; return false; }
    out = t.types.at(0);
    return true;
}

} // namespace

MftHardwareGate mft_read_hardware_gate(MfRegistry* reg, bool wow32) {
    MftHardwareGate g;
    if (reg == nullptr) return g;
    const auto read = [&](const wchar_t* name, bool& out) {
        auto v = reg->query(kMftHardwareKey, name, wow32);
        if (!v || v->reg_type != kRegDword || v->data.size() != 4) return;
        u32 d = 0;
        std::memcpy(&d, v->data.data(), 4);
        out = d != 0;
    };
    read(L"EnableDecoders", g.decoders);
    read(L"EnableEncoders", g.encoders);
    read(L"EnableVideoProcessors", g.video_processors);
    return g;
}

std::vector<MftRegistration> enumerate_transforms(const MfTransformRegistry::Snapshot& s, const MftEnumQuery& q,
                                                  const MfPluginControl& pc, const MftHardwareGate& hw) {
    u32 flags = q.flags;
    if (!q.legacy_clsid_list && flags == 0) flags = kMftEnumSync | kMftEnumLocal | kMftEnumSortAndFilter;
    u32 model = flags & (kMftEnumSync | kMftEnumAsync | kMftEnumHardware);
    if (model == 0) model = kMftEnumSync;
    const bool sort = !q.legacy_clsid_list && (flags & kMftEnumSortAndFilter) != 0;

    std::vector<const MftRegistration*> local, persistent, packaged;
    for (const auto& e : s.local) if (selected(e, q, flags, model, hw)) local.push_back(&e);
    for (const auto& e : s.persistent) if (selected(e, q, flags, model, hw)) persistent.push_back(&e);
    for (const auto& e : s.packaged) if (selected(e, q, flags, model, hw)) packaged.push_back(&e);
    std::sort(local.begin(), local.end(), [](auto* a, auto* b) { return a->order < b->order; });

    std::vector<MftRegistration> out;
    if (!sort) {
        for (auto it = local.rbegin(); it != local.rend(); ++it) out.push_back(**it);
        for (auto* e : persistent) out.push_back(*e);
        for (auto* e : packaged) out.push_back(*e);
        return out;
    }
    const auto enabled = [&](const MftRegistration* e) {
        return !(e->clsid && pc.disabled(kPluginTypeMft, *e->clsid));
    };
    for (auto* e : local) if (enabled(e)) out.push_back(*e);
    std::vector<const MftRegistration*> rest_persistent, rest_packaged, merit;
    for (auto* e : persistent) if (enabled(e)) (e->merit ? merit : rest_persistent).push_back(e);
    for (auto* e : packaged) if (enabled(e)) (e->merit ? merit : rest_packaged).push_back(e);
    std::stable_sort(merit.begin(), merit.end(), [](auto* a, auto* b) { return *a->merit > *b->merit; });
    for (auto* e : merit) out.push_back(*e);
    // The preferred entry for the query (Learn MFTEnumEx sorting).
    std::optional<MfGuid> preferred;
    const auto selector = [](const MfGuid& g) {
        const auto t = mft_guid_braced_text(g);
        return std::u16string(t.begin(), t.end());
    };
    if (q.input) preferred = pc.preferred(kPluginTypeMft, selector(q.input->subtype));
    else if (q.output) preferred = pc.preferred(kPluginTypeMftMatchOutputType, selector(q.output->subtype));
    if (preferred) {
        for (auto* list : {&rest_packaged, &rest_persistent}) {
            auto it = std::find_if(list->begin(), list->end(), [&](auto* e) { return e->clsid == preferred; });
            if (it != list->end()) {
                out.push_back(**it);
                list->erase(it);
                break;
            }
        }
    }
    for (auto* e : rest_packaged) out.push_back(*e);
    for (auto* e : rest_persistent) out.push_back(*e);
    return out;
}

// ---------------------------------------------------------------------------
// Export-facing wrappers
// ---------------------------------------------------------------------------

u32 MfTransformEnum::enumerate_activates(Marshaler& m, MftEnumQuery q, GuestAddr in, GuestAddr out, GuestAddr ppp,
                                         GuestAddr pnum, bool luid_query) {
    // Recorded "MFTEnumEx NULL ppp -> 80004003 count=0", "both NULL -> 80004003",
    // "NULL pnum: exception c0000005 array=untouched".
    if (ppp == 0) {
        if (pnum != 0) (void)m.write_u32(pnum, 0);
        return E_POINTER_HR;
    }
    if (m.write_u32(pnum, 0).is_err()) {
        (void)m.raise_access_violation(true, pnum);
        return E_POINTER_HR;
    }
    if (q.flags & ~kDefinedFlags) {
        (void)m.write_ptr(ppp, 0);
        return HR_INVALID_FLAGS;
    }
    u32 hr = S_OK_HR;
    if (!read_type(m, in, q.input, hr) || !read_type(m, out, q.output, hr)) return hr;
    const bool wow32 = !m.cpu_is_64bit();
    m_pc.ensure_seeded(wow32);
    // The snapshot owns a reference on every local class factory it lists, so
    // a concurrent MFTUnregisterLocal cannot free one before its activate
    // holds it. Each listed factory's reference goes to its activate; the
    // rest (filtered-out entries) are released here, with no lock held.
    auto snap = m_reg.snapshot_for_activation(m, q.category, wow32);
    std::vector<GuestAddr> held = std::move(snap.factory_refs);
    const auto release_held = [&] {
        for (GuestAddr f : held) (void)m_rt.release(m, f);
        held.clear();
    };
    const auto list = enumerate_transforms(snap, q, m_pc, mft_read_hardware_gate(m_reg.registry(), wow32));
    if (list.empty()) {
        release_held();
        // Recorded "MFTEnumEx no match -> 00000000 array=null count=0"; an
        // adapter query leaves the array untouched ("MFTEnum2 adapter LUID
        // with HARDWARE -> 00000000 array=untouched count=0").
        if (!luid_query) (void)m.write_ptr(ppp, 0);
        return S_OK_HR;
    }
    const u32 ptr = m.cpu_is_64bit() ? 8 : 4;
    const GuestAddr arr = m_rt.task_alloc(static_cast<u64>(list.size()) * ptr);
    if (arr == 0) {
        release_held();
        (void)m.write_ptr(ppp, 0);
        return E_OUTOFMEMORY_HR;
    }
    std::vector<GuestAddr> cells;
    for (const auto& r : list) {
        bool adopt = false;
        if (r.source == MftSource::Local && r.class_factory != 0) {
            auto h = std::find(held.begin(), held.end(), r.class_factory);
            if (h != held.end()) {
                held.erase(h);
                adopt = true;
            }
        }
        const GuestAddr c = mf_new_transform_activate(m, m_rt, m_reg, r, adopt);
        if (c == 0) {
            release_held();
            for (GuestAddr x : cells) (void)m_rt.table.release(m, x);
            m_rt.task_free(arr);
            (void)m.write_ptr(ppp, 0);
            return E_OUTOFMEMORY_HR;
        }
        cells.push_back(c);
    }
    release_held();
    for (usize i = 0; i < cells.size(); ++i) (void)m.write_ptr(arr + static_cast<GuestAddr>(i * ptr), cells[i]);
    (void)m.write_ptr(ppp, arr);
    (void)m.write_u32(pnum, static_cast<u32>(cells.size()));
    return S_OK_HR;
}

u32 MfTransformEnum::enum_ex(Marshaler& m, const MfGuid& cat, u32 flags, GuestAddr in, GuestAddr out, GuestAddr ppp,
                             GuestAddr pnum) {
    MftEnumQuery q;
    q.category = cat;
    q.flags = flags;
    return enumerate_activates(m, q, in, out, ppp, pnum, false);
}

u32 MfTransformEnum::enum2(Marshaler& m, const MfGuid& cat, u32 flags, GuestAddr in, GuestAddr out, GuestAddr attrs,
                           GuestAddr ppp, GuestAddr pnum) {
    MftEnumQuery q;
    q.category = cat;
    q.flags = flags;
    if (attrs != 0) {
        u32 hr = S_OK_HR;
        auto items = MfAttributeStore::read_any(m_rt, m, attrs, hr);
        if (!items) return hr;
        for (const auto& it : *items) {
            // Only a blob is an adapter LUID (recorded "MFTEnum2 UINT64 LUID with
            // HARDWARE -> 00000000 array=null count=0": an ordinary enumeration).
            if (it.key == MFT_ENUM_ADAPTER_LUID && it.vt == kVtBlob) q.adapter_luid = it.blob;
        }
    }
    if (q.adapter_luid && (flags & kMftEnumHardware) == 0) {
        // Learn MFTEnum2: MFT_ENUM_ADAPTER_LUID without MFT_ENUM_FLAG_HARDWARE is
        // E_INVALIDARG. (Windows 10.0.26200 corrupts its heap here: recorded
        // "MFTEnum2 adapter LUID without HARDWARE process exit=c0000374".)
        if (pnum != 0) (void)m.write_u32(pnum, 0);
        return E_INVALIDARG_HR;
    }
    return enumerate_activates(m, q, in, out, ppp, pnum, q.adapter_luid.has_value());
}

u32 MfTransformEnum::enum_clsids(Marshaler& m, const MfGuid& cat, u32 flags, GuestAddr in, GuestAddr out,
                                 GuestAddr attrs, GuestAddr pp_clsid, GuestAddr pc) {
    // Learn MFTEnum: Flags is reserved and pAttributes ignored (recorded
    // "MFTEnum Flags=0xffffffff -> 00000000 count=1", "non-NULL pAttributes ->
    // 00000000 count=1").
    (void)flags;
    (void)attrs;
    // Recorded "MFTEnum NULL ppclsid -> 80004003 count=0"; a NULL pcMFTs ends the
    // Windows process ("MFTEnum NULL pc process: exit=c0000374"): it faults here.
    if (pp_clsid == 0) {
        if (pc != 0) (void)m.write_u32(pc, 0);
        return E_POINTER_HR;
    }
    if (m.write_u32(pc, 0).is_err()) {
        (void)m.raise_access_violation(true, pc);
        return E_POINTER_HR;
    }
    MftEnumQuery q;
    q.category = cat;
    q.legacy_clsid_list = true;
    u32 hr = S_OK_HR;
    if (!read_type(m, in, q.input, hr) || !read_type(m, out, q.output, hr)) return hr;
    const bool wow32 = !m.cpu_is_64bit();
    const auto list = enumerate_transforms(m_reg.snapshot(cat, wow32), q, m_pc, mft_read_hardware_gate(m_reg.registry(), wow32));
    if (list.empty()) {
        (void)m.write_ptr(pp_clsid, 0);  // recorded "MFTEnum no match -> 00000000 array=null count=0"
        return S_OK_HR;
    }
    const GuestAddr arr = m_rt.task_alloc(list.size() * 16);
    if (arr == 0) {
        (void)m.write_ptr(pp_clsid, 0);
        return E_OUTOFMEMORY_HR;
    }
    for (usize i = 0; i < list.size(); ++i) (void)MfAttributeStore::write_guid(m, arr + static_cast<GuestAddr>(i * 16), *list[i].clsid);
    (void)m.write_ptr(pp_clsid, arr);
    (void)m.write_u32(pc, static_cast<u32>(list.size()));
    return S_OK_HR;
}

u32 MfTransformEnum::get_mft_merit(Marshaler& m, GuestAddr mft, u32 cb, GuestAddr verifier, GuestAddr merit) {
    (void)cb;
    (void)verifier;
    // Recorded "MFGetMFTMerit(H264, NULL merit) -> 80004003".
    if (merit == 0) return E_POINTER_HR;
    // Recorded: *pdwMerit is 0 on every failure ("MFGetMFTMerit(H264, 0, NULL) ->
    // 8000ffff merit=0", "MFGetMFTMerit(NULL): exception c0000005 merit=0").
    if (m.write_u32(merit, 0).is_err()) {
        (void)m.raise_access_violation(true, merit);
        return E_POINTER_HR;
    }
    if (mft == 0) {
        (void)m.raise_access_violation(false, 0);
        return E_POINTER_HR;
    }
    // Vitreo has no codec-merit certificate authority, so no MFT carries a
    // verifiable merit: the recorded result for an in-box (uncertified)
    // decoder and for an application MFT, without calling the MFT
    // ("MFGetMFTMerit(probe MFT) -> 8000ffff merit=0 GetAttributes calls=0 other calls=0").
    return E_UNEXPECTED_HR;
}

} // namespace vitreo::winapi::mfplat

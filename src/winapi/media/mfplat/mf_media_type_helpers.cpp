// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_media_type_helpers.hpp"

#include "winapi/media/mfplat/mf_guids.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mfplat {

using namespace mfguid;
using mfconv::AmMediaType;
using mfconv::Items;

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 MF_E_UNSUPPORTED_REPRESENTATION_HR = 0xC00D36B7u;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

std::vector<u8> read_block(Marshaler& m, GuestAddr at, u32 n, bool& ok) {
    std::vector<u8> b(n);
    ok = n == 0 || m.memory().read_bytes(at, b.data(), n).is_ok();
    return b;
}

/// Guest bytes of @p at or the recorded access violation (read).
bool read_or_fault(Marshaler& m, GuestAddr at, u32 n, std::vector<u8>& out) {
    bool ok = false;
    out = read_block(m, at, n, ok);
    if (!ok) (void)m.raise_access_violation(false, at);
    return ok;
}

GuestAddr task_copy(MfRuntime& rt, Marshaler& m, const std::vector<u8>& b) {
    const GuestAddr p = rt.task_alloc(b.empty() ? 1 : b.size());
    if (p == 0) return 0;
    if (!b.empty() && m.memory().write_bytes(p, b.data(), b.size()).is_err()) {
        rt.task_free(p);
        return 0;
    }
    return p;
}

bool is_supported_representation(const MfGuid& g) {
    return g == AM_MEDIA_TYPE_REPRESENTATION || g == FORMAT_VideoInfo || g == FORMAT_VideoInfo2 ||
           g == FORMAT_MFVideoFormat;
}

} // namespace

MfGuid mf_read_guid_arg(Marshaler& m, usize& index) {
    MfGuid g{};
    if (m.cpu_is_64bit()) {
        // x64: a by-value struct larger than 8 bytes is passed by reference.
        (void)MfAttributeStore::read_guid(m, m.arg_ptr(index), g);
        index += 1;
        return g;
    }
    u32 d[4];
    for (usize i = 0; i < 4; ++i) d[i] = m.arg32(index + i);
    std::memcpy(&g, d, 16);
    index += 4;
    return g;
}

// ---------------------------------------------------------------------------
// AM_MEDIA_TYPE in guest memory
// ---------------------------------------------------------------------------

u32 mf_am_struct_size(bool is64) { return is64 ? 88u : 72u; }

u32 mf_write_am(MfRuntime& rt, Marshaler& m, GuestAddr at, const AmMediaType& am) {
    const bool is64 = m.cpu_is_64bit();
    GuestAddr pb = 0;
    if (!am.format.empty()) {
        pb = task_copy(rt, m, am.format);
        if (pb == 0) return E_OUTOFMEMORY_HR;
    }
    std::vector<u8> b(mf_am_struct_size(is64), 0);
    std::memcpy(b.data(), &am.major, 16);
    std::memcpy(b.data() + 16, &am.subtype, 16);
    std::memcpy(b.data() + 32, &am.fixed_size, 4);
    std::memcpy(b.data() + 36, &am.temporal, 4);
    std::memcpy(b.data() + 40, &am.sample_size, 4);
    std::memcpy(b.data() + 44, &am.format_type, 16);
    const u32 cb = static_cast<u32>(am.format.size());
    if (is64) {
        std::memcpy(b.data() + 72, &cb, 4);
        const u64 p = pb;
        std::memcpy(b.data() + 80, &p, 8);
    } else {
        std::memcpy(b.data() + 64, &cb, 4);
        const u32 p = static_cast<u32>(pb);
        std::memcpy(b.data() + 68, &p, 4);
    }
    if (m.memory().write_bytes(at, b.data(), b.size()).is_err()) {
        if (pb) rt.task_free(pb);
        (void)m.raise_access_violation(true, at);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

bool mf_read_am(Marshaler& m, GuestAddr at, AmMediaType& out) {
    const bool is64 = m.cpu_is_64bit();
    std::vector<u8> b;
    if (!read_or_fault(m, at, mf_am_struct_size(is64), b)) return false;
    std::memcpy(&out.major, b.data(), 16);
    std::memcpy(&out.subtype, b.data() + 16, 16);
    std::memcpy(&out.fixed_size, b.data() + 32, 4);
    std::memcpy(&out.temporal, b.data() + 36, 4);
    std::memcpy(&out.sample_size, b.data() + 40, 4);
    std::memcpy(&out.format_type, b.data() + 44, 16);
    u32 cb = 0;
    u64 pb = 0;
    if (is64) {
        std::memcpy(&cb, b.data() + 72, 4);
        std::memcpy(&pb, b.data() + 80, 8);
    } else {
        u32 p32 = 0;
        std::memcpy(&cb, b.data() + 64, 4);
        std::memcpy(&p32, b.data() + 68, 4);
        pb = p32;
    }
    out.format.clear();
    if (cb != 0 && pb != 0) return read_or_fault(m, static_cast<GuestAddr>(pb), cb, out.format);
    return true;
}

// ---------------------------------------------------------------------------
// Representations
// ---------------------------------------------------------------------------

u32 mf_get_representation(MfRuntime& rt, Marshaler& m, const Items& items, const MfGuid& rep, GuestAddr ppv,
                          i32 stride) {
    if (ppv == 0) {
        (void)m.raise_access_violation(true, 0);  // recorded "GetRepresentation(AM, NULL ppv): exception"
        return E_POINTER_HR;
    }
    // Recorded: FORMAT_WaveFormatEx, FORMAT_MPEG2Video, GUID_NULL and any
    // other GUID are not representations a media type offers.
    if (!is_supported_representation(rep)) return MF_E_UNSUPPORTED_REPRESENTATION_HR;
    AmMediaType am;
    const MfGuid request = rep == AM_MEDIA_TYPE_REPRESENTATION ? MfGuid{} : rep;
    if (const u32 hr = mfconv::am_from_items(items, request, stride, am); hr != S_OK_HR) return hr;
    const GuestAddr block = rt.task_alloc(mf_am_struct_size(m.cpu_is_64bit()));
    if (block == 0) return E_OUTOFMEMORY_HR;
    if (const u32 hr = mf_write_am(rt, m, block, am); hr != S_OK_HR) {
        rt.task_free(block);
        return hr;
    }
    if (m.write_ptr(ppv, block).is_err()) {
        (void)m.raise_access_violation(true, ppv);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 mf_free_representation(MfRuntime& rt, Marshaler& m, const MfGuid& rep, GuestAddr pv) {
    if (!is_supported_representation(rep)) return MF_E_UNSUPPORTED_REPRESENTATION_HR;
    if (pv == 0) return E_POINTER_HR;
    const bool is64 = m.cpu_is_64bit();
    const auto pb = m.read_ptr(pv + (is64 ? 80u : 68u));
    if (pb.is_ok() && pb.value() != 0) rt.task_free(static_cast<GuestAddr>(pb.value()));
    rt.task_free(pv);
    return S_OK_HR;
}

// ---------------------------------------------------------------------------
// IMFAudioMediaType / IMFVideoMediaType
// ---------------------------------------------------------------------------

std::optional<MfIface> MfAudioMediaTypeObject::query(const MfGuid& iid) const {
    // Recorded: answers IMFMediaType and IMFAudioMediaType, not IMFVideoMediaType.
    if (iid == MfObjectTable::iid(MfIface::Attributes) || iid == MfObjectTable::iid(MfIface::MediaType) ||
        iid == MfObjectTable::iid(MfIface::AudioMediaType)) {
        return MfIface::AudioMediaType;
    }
    return std::nullopt;
}

u64 MfAudioMediaTypeObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (slot != 38) return MfMediaTypeObject::call(iface, slot, m);
    // const WAVEFORMATEX* GetAudioFormat(void): the type's current format
    // (recorded: it follows SetUINT32 changes), owned by the type; NULL when
    // the type has no WAVEFORMATEX form (recorded for MFCreateAudioMediaType(NULL)).
    std::vector<u8> wfx;
    if (mfconv::wave_format_from_items(attrs.items(), 0, wfx) != S_OK_HR) return 0;
    const GuestAddr p = task_copy(m_rt, m, wfx);
    if (p == 0) return 0;
    std::lock_guard<std::mutex> lock(m_view_mutex);
    m_views.push_back(p);
    return p;
}

void MfAudioMediaTypeObject::on_final_release(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_view_mutex);
        for (const GuestAddr p : m_views) m_rt.task_free(p);
        m_views.clear();
    }
    MfMediaTypeObject::on_final_release(m);
}

std::optional<MfIface> MfVideoMediaTypeObject::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::Attributes) || iid == MfObjectTable::iid(MfIface::MediaType) ||
        iid == MfObjectTable::iid(MfIface::VideoMediaType)) {
        return MfIface::VideoMediaType;
    }
    return std::nullopt;
}

u64 MfVideoMediaTypeObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (slot == 38) {
        // const MFVIDEOFORMAT* GetVideoFormat(void): regenerated from the
        // attributes on each call (recorded "after SetUINT64(frame size)").
        std::vector<u8> fmt;
        mfconv::mf_video_format_from_items(attrs.items(), fmt);
        const GuestAddr p = task_copy(m_rt, m, fmt);
        if (p == 0) return 0;
        std::lock_guard<std::mutex> lock(m_view_mutex);
        m_views.push_back(p);
        return p;
    }
    if (slot == 39) {
        // GetVideoRepresentation(GUID, LPVOID*, LONG lStride)
        usize i = 1;
        const MfGuid rep = mf_read_guid_arg(m, i);
        const GuestAddr ppv = m.arg_ptr(i);
        const i32 stride = static_cast<i32>(m.arg32(i + 1));
        return mf_get_representation(m_rt, m, attrs.items(), rep, ppv, stride);
    }
    return MfMediaTypeObject::call(iface, slot, m);
}

void MfVideoMediaTypeObject::on_final_release(Marshaler& m) {
    {
        std::lock_guard<std::mutex> lock(m_view_mutex);
        for (const GuestAddr p : m_views) m_rt.task_free(p);
        m_views.clear();
    }
    MfMediaTypeObject::on_final_release(m);
}

// ---------------------------------------------------------------------------
// Helper exports
// ---------------------------------------------------------------------------

std::optional<Items> MfMediaTypeHelpers::read_type(Marshaler& m, GuestAddr type, u32& hr) {
    return MfAttributeStore::read_any(m_rt, m, type, hr);
}

u32 MfMediaTypeHelpers::write_type(Marshaler& m, GuestAddr type, const Items& items) {
    if (auto own = m_rt.table.find_as<MfAttributeObject>(type)) {
        own->attrs.clear(m);
        for (const auto& it : items) own->attrs.set(m, it);
        return S_OK_HR;
    }
    // A guest IMFMediaType: DeleteAllItems + SetItem through its vtable.
    MfAttributeStore staged(m_rt);
    for (const auto& it : items) staged.set(m, it);
    const u32 hr = staged.copy_to(m, type);
    staged.clear(m);
    return hr;
}

u32 MfMediaTypeHelpers::publish_type(Marshaler& m, std::shared_ptr<MfMediaTypeObject> obj, MfIface iface,
                                     const Items& items, GuestAddr out) {
    for (const auto& it : items) obj->attrs.set(m, it);
    const GuestAddr cell = m_rt.table.create(m, obj, iface);
    if (cell == 0) {
        obj->on_final_release(m);
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)m_rt.table.release(m, cell);
        (void)m.raise_access_violation(true, out);  // recorded "(NULL out): exception"
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfMediaTypeHelpers::init_from_wave_format_ex(Marshaler& m, GuestAddr type, GuestAddr wfx, u32 cb) {
    if (type == 0 || wfx == 0) return E_POINTER_HR;  // recorded "(NULL type)" / "(NULL wfx)" -> 80004003
    std::vector<u8> b;
    if (!read_or_fault(m, wfx, std::max(cb, mfconv::kWaveFormatExSize), b)) return E_POINTER_HR;
    b.resize(cb);
    Items items;
    if (const u32 hr = mfconv::items_from_wave_format(b.data(), cb, items); hr != S_OK_HR) return hr;
    return write_type(m, type, items);
}

u32 MfMediaTypeHelpers::create_wave_format_ex(Marshaler& m, GuestAddr type, GuestAddr out_wfx, GuestAddr out_cb,
                                              u32 flags) {
    u32 hr = S_OK_HR;
    if (type == 0) {
        (void)m.raise_access_violation(false, 0);  // recorded "(NULL type): exception"
        return E_POINTER_HR;
    }
    auto items = read_type(m, type, hr);
    if (!items) return hr;
    std::vector<u8> wfx;
    if (hr = mfconv::wave_format_from_items(*items, flags, wfx); hr != S_OK_HR) return hr;
    if (out_wfx == 0) {
        (void)m.raise_access_violation(true, 0);  // recorded "(NULL out): exception"
        return E_POINTER_HR;
    }
    const GuestAddr p = task_copy(m_rt, m, wfx);
    if (p == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_ptr(out_wfx, p);
    if (out_cb != 0) (void)m.write_u32(out_cb, static_cast<u32>(wfx.size()));  // recorded: NULL size allowed
    return S_OK_HR;
}

u32 MfMediaTypeHelpers::init_from_video_info_header(Marshaler& m, GuestAddr type, GuestAddr vih, u32 cb,
                                                    GuestAddr subtype, bool v2) {
    if (type == 0) return E_POINTER_HR;
    if (vih == 0) {
        (void)m.raise_access_violation(false, 0);  // recorded "(NULL vih): exception"
        return E_POINTER_HR;
    }
    MfGuid sub{};
    if (subtype != 0 && !MfAttributeStore::read_guid(m, subtype, sub)) {
        (void)m.raise_access_violation(false, subtype);
        return E_POINTER_HR;
    }
    std::vector<u8> b;
    if (cb != 0 && !read_or_fault(m, vih, cb, b)) return E_POINTER_HR;
    Items items;
    if (const u32 hr = mfconv::items_from_video_info(b.data(), cb, subtype ? &sub : nullptr, v2, items); hr != S_OK_HR) {
        return hr;
    }
    return write_type(m, type, items);
}

u32 MfMediaTypeHelpers::init_from_mpeg_video_info(Marshaler& m, GuestAddr type, GuestAddr info, u32 cb,
                                                  GuestAddr subtype, bool mpeg2) {
    if (type == 0) return E_POINTER_HR;
    if (info == 0) {
        (void)m.raise_access_violation(false, 0);
        return E_POINTER_HR;
    }
    MfGuid sub{};
    if (subtype != 0 && !MfAttributeStore::read_guid(m, subtype, sub)) {
        (void)m.raise_access_violation(false, subtype);
        return E_POINTER_HR;
    }
    std::vector<u8> b;
    if (cb != 0 && !read_or_fault(m, info, cb, b)) return E_POINTER_HR;
    Items items;
    if (const u32 hr = mfconv::items_from_mpeg_video_info(b.data(), cb, subtype ? &sub : nullptr, mpeg2, items);
        hr != S_OK_HR) {
        return hr;
    }
    return write_type(m, type, items);
}

u32 MfMediaTypeHelpers::init_from_mf_video_format(Marshaler& m, GuestAddr type, GuestAddr fmt, u32 cb) {
    if (type == 0) return E_POINTER_HR;
    if (fmt == 0) {
        (void)m.raise_access_violation(false, 0);
        return E_POINTER_HR;
    }
    std::vector<u8> b;
    if (cb != 0 && !read_or_fault(m, fmt, cb, b)) return E_POINTER_HR;
    Items items;
    if (const u32 hr = mfconv::items_from_mf_video_format(b.data(), cb, items); hr != S_OK_HR) return hr;
    return write_type(m, type, items);
}

u32 MfMediaTypeHelpers::create_mf_video_format(Marshaler& m, GuestAddr type, GuestAddr out_fmt, GuestAddr out_cb) {
    u32 hr = S_OK_HR;
    if (type == 0) {
        (void)m.raise_access_violation(false, 0);
        return E_POINTER_HR;
    }
    auto items = read_type(m, type, hr);
    if (!items) return hr;
    std::vector<u8> f;
    mfconv::mf_video_format_from_items(*items, f);
    if (out_fmt == 0) {
        (void)m.raise_access_violation(true, 0);  // recorded "(NULL out): exception"
        return E_POINTER_HR;
    }
    const GuestAddr p = task_copy(m_rt, m, f);
    if (p == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_ptr(out_fmt, p);
    if (out_cb != 0) (void)m.write_u32(out_cb, static_cast<u32>(f.size()));  // recorded: NULL cb allowed
    return S_OK_HR;
}

u32 MfMediaTypeHelpers::init_video_format(Marshaler& m, GuestAddr fmt, u32 standard) {
    std::vector<u8> f;
    if (const u32 hr = mfconv::init_video_format(standard, f); hr != S_OK_HR) return hr;
    if (m.memory().write_bytes(fmt, f.data(), f.size()).is_err()) {
        (void)m.raise_access_violation(true, fmt);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfMediaTypeHelpers::init_video_format_rgb(Marshaler& m, GuestAddr fmt, u32 w, u32 h, u32 d3dfmt) {
    std::vector<u8> f;
    if (const u32 hr = mfconv::init_video_format_rgb(w, h, d3dfmt, f); hr != S_OK_HR) return hr;
    if (m.memory().write_bytes(fmt, f.data(), f.size()).is_err()) {
        (void)m.raise_access_violation(true, fmt);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

namespace {
// mfapi.h: MF_MT_WRAPPED_TYPE {4d3f7b23-d02f-4e6c-9bee-e4bf2c6c695d}.
constexpr MfGuid kMfMtWrappedType = mf_guid(0x4d3f7b23, 0xd02f, 0x4e6c, 0x9b, 0xee, 0xe4, 0xbf, 0x2c, 0x6c, 0x69, 0x5d);
constexpr u32 kMfEAttributeNotFoundHr = 0xC00D36E6u;  // MF_E_ATTRIBUTENOTFOUND
}  // namespace

u32 MfMediaTypeHelpers::wrap_media_type(Marshaler& m, GuestAddr orig, GuestAddr major, GuestAddr sub, GuestAddr out) {
    if (orig == 0) {
        (void)m.raise_access_violation(false, 0);  // "(NULL orig): exception c0000005"
        return E_POINTER_HR;
    }
    MfGuid maj{}, st{};
    if (!MfAttributeStore::read_guid(m, major, maj)) {
        (void)m.raise_access_violation(false, major);
        return E_POINTER_HR;
    }
    if (!MfAttributeStore::read_guid(m, sub, st)) {
        (void)m.raise_access_violation(false, sub);
        return E_POINTER_HR;
    }
    u32 hr = S_OK_HR;
    auto items = read_type(m, orig, hr);
    if (!items) return hr;
    // MFGetAttributesAsBlob of the original: IUnknown items are not serialised.
    MfAttributeStore scratch(m_rt);
    for (const auto& it : *items)
        if (it.vt != kVtUnknown) scratch.set(m, it);
    Items wrapped;
    mfconv::put_guid(wrapped, MF_MT_MAJOR_TYPE, maj);
    mfconv::put_blob(wrapped, kMfMtWrappedType, scratch.to_blob_bytes());
    mfconv::put_guid(wrapped, MF_MT_SUBTYPE, st);
    return publish_type(m, std::make_shared<MfMediaTypeObject>(m_rt), MfIface::MediaType, wrapped, out);
}

u32 MfMediaTypeHelpers::unwrap_media_type(Marshaler& m, GuestAddr wrap, GuestAddr out) {
    if (wrap == 0) {
        (void)m.raise_access_violation(false, 0);
        return E_POINTER_HR;
    }
    u32 hr = S_OK_HR;
    auto items = read_type(m, wrap, hr);
    if (!items) return hr;
    const std::vector<u8>* blob = mfconv::get_blob(*items, kMfMtWrappedType);
    if (blob == nullptr) {
        (void)m.write_ptr(out, 0);  // "(not wrapped) -> c00d36e6 null"
        return kMfEAttributeNotFoundHr;
    }
    auto orig = MfAttributeStore::parse_blob(*blob);
    if (!orig) {
        (void)m.write_ptr(out, 0);
        return E_INVALIDARG_HR;  // MFInitAttributesFromBlob's refusal of a malformed blob
    }
    return publish_type(m, std::make_shared<MfMediaTypeObject>(m_rt), MfIface::MediaType, *orig, out);
}

u32 MfMediaTypeHelpers::create_video_media_type_from_subtype(Marshaler& m, GuestAddr subtype, GuestAddr out) {
    MfGuid sub{};
    if (!MfAttributeStore::read_guid(m, subtype, sub)) {
        (void)m.raise_access_violation(false, subtype);  // recorded "(NULL): exception"
        return E_POINTER_HR;
    }
    Items items;
    mfconv::put_guid(items, MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mfconv::put_guid(items, MF_MT_SUBTYPE, sub);
    return publish_type(m, std::make_shared<MfVideoMediaTypeObject>(m_rt), MfIface::VideoMediaType, items, out);
}

u32 MfMediaTypeHelpers::create_video_media_type(Marshaler& m, GuestAddr fmt, GuestAddr out) {
    Items items;
    if (fmt == 0) {
        // Recorded: a NULL format gives a video type with only its major type.
        mfconv::put_guid(items, MF_MT_MAJOR_TYPE, MFMediaType_Video);
    } else {
        const u32 size = m.read_u32(fmt).value_or(0);
        std::vector<u8> b;
        if (!read_or_fault(m, fmt, std::max(size, mfconv::kMfVideoFormatSize), b)) return E_POINTER_HR;
        if (const u32 hr = mfconv::items_from_mf_video_format(b.data(), static_cast<u32>(b.size()), items);
            hr != S_OK_HR) {
            return hr;
        }
    }
    return publish_type(m, std::make_shared<MfVideoMediaTypeObject>(m_rt), MfIface::VideoMediaType, items, out);
}

u32 MfMediaTypeHelpers::create_video_type_from_video_info(Marshaler& m, GuestAddr vih, u32 cb, u32 par_x, u32 par_y,
                                                           u32 interlace, u64 flags, GuestAddr subtype, GuestAddr out,
                                                           bool v2) {
    if (vih == 0) {
        (void)m.raise_access_violation(false, 0);
        return E_POINTER_HR;
    }
    MfGuid sub{};
    if (subtype != 0 && !MfAttributeStore::read_guid(m, subtype, sub)) {
        (void)m.raise_access_violation(false, subtype);
        return E_POINTER_HR;
    }
    if (flags != 0) {
        // Learn: AdditionalVideoFlags / VideoFlags are MFVideoFlags; no
        // recording shows which attributes Windows derives from them yet.
        static std::atomic<bool> said{false};
        if (!said.exchange(true))
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED mfplat.dll!MFCreateVideoMediaTypeFromVideoInfoHeader%s: "
                                 "non-zero video flags\n", v2 ? "2" : "");
        return E_NOTIMPL_HR;
    }
    std::vector<u8> b;
    if (cb != 0 && !read_or_fault(m, vih, cb, b)) return E_POINTER_HR;
    Items items;
    // Recorded "VideoInfoHeader2 short size -> 80070057": the same size
    // rule as MFInitMediaTypeFromVideoInfoHeader2.
    if (const u32 hr = mfconv::items_from_video_info(b.data(), cb, subtype ? &sub : nullptr, v2, items); hr != S_OK_HR)
        return hr;
    if (!v2) {
        auto replace = [&items](const MfGuid& key) {
            items.erase(std::remove_if(items.begin(), items.end(), [&](const mfconv::Item& i) { return i.key == key; }),
                        items.end());
        };
        // Recorded "VideoInfoHeader RGB32 176x144 MF_MT_PIXEL_ASPECT_RATIO
        // -> u64=1,1" and "MF_MT_INTERLACE_MODE -> u32=2" for (1, 1,
        // MFVideoInterlace_Progressive).
        if (par_x != 0 && par_y != 0) {
            replace(MF_MT_PIXEL_ASPECT_RATIO);
            mfconv::put_pair(items, MF_MT_PIXEL_ASPECT_RATIO, par_x, par_y);
        }
        replace(MF_MT_INTERLACE_MODE);
        if (interlace != 0) mfconv::put_u32(items, MF_MT_INTERLACE_MODE, interlace);
    }
    // Recorded "VideoInfoHeader2 NULL out: exception c0000005".
    return publish_type(m, std::make_shared<MfVideoMediaTypeObject>(m_rt), MfIface::VideoMediaType, items, out);
}

u32 MfMediaTypeHelpers::create_video_type_from_bitmap_info(Marshaler& m, GuestAddr bmih, u32 cb,
                                                            const mfconv::BitmapTypeArgs& a, GuestAddr out) {
    if (bmih == 0 || out == 0) return E_POINTER_HR;
    std::vector<u8> b;
    if (!read_or_fault(m, bmih, cb, b)) return E_POINTER_HR;
    Items items;
    if (const u32 hr = mfconv::items_from_bitmap_info(b.data(), cb, a, items); hr != S_OK_HR) {
        (void)m.write_ptr(out, 0);  // "-> 80070057 null"
        return hr;
    }
    return publish_type(m, std::make_shared<MfVideoMediaTypeObject>(m_rt), MfIface::VideoMediaType, items, out);
}

u32 MfMediaTypeHelpers::create_from_representation(Marshaler& m, const MfGuid& rep, GuestAddr pv, GuestAddr out) {
    // "FromRepresentation(unknown representation GUID) -> c00d36b7" (a
    // FORMAT_VideoInfo GUID: GetRepresentation's other formats are not
    // taken here); "(NULL representation) -> 80070057".
    if (rep != AM_MEDIA_TYPE_REPRESENTATION) return MF_E_UNSUPPORTED_REPRESENTATION_HR;
    if (pv == 0) return E_INVALIDARG_HR;
    AmMediaType am;
    if (!mf_read_am(m, pv, am)) return E_POINTER_HR;  // read_or_fault raised the fault
    Items items;
    if (const u32 hr = mfconv::items_from_am(am, items); hr != S_OK_HR) return hr;
    // MFInitMediaTypeFromAMMediaType's attributes without MF_MT_AM_FORMAT_TYPE
    // ("FromRepresentation(AM_MEDIA_TYPE of NV12) count -> 00000000 10").
    std::erase_if(items, [](const mfconv::Item& i) { return i.key == MF_MT_AM_FORMAT_TYPE; });
    return publish_type(m, std::make_shared<MfMediaTypeObject>(m_rt), MfIface::MediaType, items, out);
}

u32 MfMediaTypeHelpers::create_audio_media_type(Marshaler& m, GuestAddr wfx, GuestAddr out) {
    Items items;
    if (wfx == 0) {
        // Recorded: a NULL format gives an audio type with only its major type.
        mfconv::put_guid(items, MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    } else {
        const u16 cb_size = m.read_u16(wfx).is_ok() ? m.read_u16(wfx + 16).value_or(0) : 0;
        std::vector<u8> b;
        if (!read_or_fault(m, wfx, mfconv::kWaveFormatExSize + cb_size, b)) return E_POINTER_HR;
        if (const u32 hr = mfconv::items_from_wave_format(b.data(), static_cast<u32>(b.size()), items); hr != S_OK_HR) {
            return hr;
        }
    }
    return publish_type(m, std::make_shared<MfAudioMediaTypeObject>(m_rt), MfIface::AudioMediaType, items, out);
}

u32 MfMediaTypeHelpers::create_am_media_type(Marshaler& m, GuestAddr type, const MfGuid& format, GuestAddr out) {
    u32 hr = S_OK_HR;
    auto items = read_type(m, type, hr);
    if (!items) return hr;
    AmMediaType am;
    if (hr = mfconv::am_from_items(*items, format, 0, am); hr != S_OK_HR) return hr;
    const GuestAddr block = m_rt.task_alloc(mf_am_struct_size(m.cpu_is_64bit()));
    if (block == 0) return E_OUTOFMEMORY_HR;
    if (hr = mf_write_am(m_rt, m, block, am); hr != S_OK_HR) {
        m_rt.task_free(block);
        return hr;
    }
    if (m.write_ptr(out, block).is_err()) {
        (void)mf_free_representation(m_rt, m, AM_MEDIA_TYPE_REPRESENTATION, block);
        (void)m.raise_access_violation(true, out);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfMediaTypeHelpers::init_am_media_type(Marshaler& m, GuestAddr type, const MfGuid& format, GuestAddr am_at) {
    u32 hr = S_OK_HR;
    auto items = read_type(m, type, hr);
    if (!items) return hr;
    AmMediaType am;
    if (hr = mfconv::am_from_items(*items, format, 0, am); hr != S_OK_HR) return hr;
    return mf_write_am(m_rt, m, am_at, am);
}

u32 MfMediaTypeHelpers::init_from_am_media_type(Marshaler& m, GuestAddr type, GuestAddr am_at) {
    if (am_at == 0) {
        (void)m.raise_access_violation(false, 0);  // recorded "(NULL am): exception"
        return E_POINTER_HR;
    }
    if (type == 0) return E_POINTER_HR;
    AmMediaType am;
    if (!mf_read_am(m, am_at, am)) return E_POINTER_HR;
    Items items;
    if (const u32 hr = mfconv::items_from_am(am, items); hr != S_OK_HR) return hr;
    return write_type(m, type, items);
}

u32 MfMediaTypeHelpers::compare_full_to_partial(Marshaler& m, GuestAddr full, GuestAddr partial) {
    u32 hr = S_OK_HR;
    auto f = read_type(m, full, hr);
    auto p = f ? read_type(m, partial, hr) : std::nullopt;
    if (!f || !p) return 0;
    return mfconv::compare_full_to_partial(*f, *p) ? 1u : 0u;
}

u32 MfMediaTypeHelpers::average_time_to_frame_rate(Marshaler& m, u64 avg, GuestAddr num, GuestAddr den) {
    u32 n = 0, d = 0;
    mfconv::average_time_to_frame_rate(avg, n, d);
    if (m.write_u32(num, n).is_err()) {
        (void)m.raise_access_violation(true, num);  // recorded "(NULL num): exception"
        return E_POINTER_HR;
    }
    if (m.write_u32(den, d).is_err()) {
        (void)m.raise_access_violation(true, den);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfMediaTypeHelpers::get_uncompressed_video_format(Marshaler& m, GuestAddr fmt) {
    // Recorded: the surfaceInfo.Format DWORD (22 for RGB32, the FourCC for
    // NV12 from MFInitVideoFormat, 0 when only guidFormat is set).
    auto v = m.read_u32(fmt + 160);
    if (v.is_err()) {
        (void)m.raise_access_violation(false, fmt + 160);
        return 0;
    }
    return v.value();
}

} // namespace vitreo::winapi::mfplat

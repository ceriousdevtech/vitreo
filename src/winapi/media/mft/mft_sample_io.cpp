// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mft/mft_sample_io.hpp"

#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_d3d9_samples.hpp"
#include "winapi/media/mft/mft_video_frame.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_image_layout.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"
#include "winapi/media/mft/mft_constants.hpp"
#include "vitreo/graphics_iids.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace vitreo::winapi::inline mft {

namespace {

using namespace mft;

// Guest scratch for out-parameters and by-reference GUIDs of one call
// sequence (freed on scope exit).
class Scratch {
public:
    Scratch(MfRuntime& rt, u32 bytes) : m_rt(rt), m_addr(rt.task_alloc(bytes)) {}
    ~Scratch() { m_rt.task_free(m_addr); }
    [[nodiscard]] GuestAddr at(u32 off) const { return m_addr ? m_addr + off : 0; }
    [[nodiscard]] bool ok() const { return m_addr != 0; }

private:
    MfRuntime& m_rt;
    GuestAddr m_addr;
};

constexpr u32 kGuidAt = 0, kOut0 = 16, kOut1 = 24, kOut2 = 32, kScratchBytes = 48;

u32 call(MfRuntime& rt, Marshaler& m, GuestAddr self, MfIface iface, const char* method,
         std::initializer_list<u64> rest) {
    u64 args[8] = {self};
    usize n = 1;
    for (u64 a : rest) args[n++] = a;
    return rt.call(m, self, mft_slot(iface, method), args, n);
}

// A LONGLONG / UINT64 by value: one argument on x64, two stack DWORDs (low,
// high) in the x86 stdcall frame.
u32 call64(MfRuntime& rt, Marshaler& m, GuestAddr self, MfIface iface, const char* method, u64 first,
           std::optional<u64> pre = std::nullopt) {
    u64 args[4] = {self};
    usize n = 1;
    if (pre) args[n++] = *pre;
    if (m.cpu_is_64bit()) {
        args[n++] = first;
    } else {
        args[n++] = first & 0xFFFFFFFFu;
        args[n++] = first >> 32;
    }
    return rt.call(m, self, mft_slot(iface, method), args, n);
}

bool write_guid(Marshaler& m, GuestAddr at, const MfGuid& g) { return m.write_struct<MfGuid>(at, g).is_ok(); }

// d3d9.h: IID_IDirect3DSurface9, IDirect3DSurface9 GetDesc 12 / LockRect 13 /
// UnlockRect 14; mfidl.h MR_BUFFER_SERVICE; IMFGetService::GetService 3.
constexpr MfGuid kMrBufferService = mf_guid(0xa562248c, 0x9ac6, 0x4ffc, 0x9f, 0xba, 0x3a, 0xf8, 0xf8, 0xad, 0x1a, 0x4d);
constexpr u32 kSurfGetDesc = 12, kSurfLockRect = 13, kSurfUnlockRect = 14, kGetService = 3;

u32 vcall(MfRuntime& rt, Marshaler& m, GuestAddr self, u32 slot, std::initializer_list<u64> rest) {
    u64 args[8] = {self};
    usize n = 1;
    for (u64 a : rest) args[n++] = a;
    return rt.call(m, self, slot, args, n);
}

/// MFGetService(@p buffer, MR_BUFFER_SERVICE, IID_IDirect3DSurface9): one
/// reference, 0 when the buffer is not a surface buffer.
GuestAddr buffer_surface(MfRuntime& rt, Marshaler& m, GuestAddr buffer) {
    if (auto host = rt.table.find_as<MfD3D9SurfaceBuffer>(buffer)) {
        Scratch s(rt, kScratchBytes);
        if (!s.ok() || host->surface() == 0 || !write_guid(m, s.at(kGuidAt), kIID_IDirect3DSurface9)) return 0;
        (void)m.write_ptr(s.at(kOut0), 0);
        if (rt.query(m, host->surface(), s.at(kGuidAt), s.at(kOut0)) != kSOk) return 0;
        return m.read_ptr(s.at(kOut0)).value_or(0);
    }
    Scratch s(rt, 64);
    if (!s.ok() || !write_guid(m, s.at(0), IID_IMFGetService)) return 0;
    (void)m.write_ptr(s.at(48), 0);
    if (rt.query(m, buffer, s.at(0), s.at(48)) != kSOk) return 0;
    const GuestAddr gs = m.read_ptr(s.at(48)).value_or(0);
    if (gs == 0) return 0;
    GuestAddr surface = 0;
    if (write_guid(m, s.at(0), kMrBufferService) && write_guid(m, s.at(16), kIID_IDirect3DSurface9)) {
        (void)m.write_ptr(s.at(32), 0);
        if (vcall(rt, m, gs, kGetService, {s.at(0), s.at(16), s.at(32)}) == kSOk) surface = m.read_ptr(s.at(32)).value_or(0);
    }
    (void)rt.release(m, gs);
    return surface;
}

// The fast path: a Vitreo sample whose buffers are all Vitreo buffers,
// read with the objects' own Lock semantics and no guest call.
bool read_host(MfRuntime& rt, Marshaler& m, GuestAddr sample, MftInputSample& out, u32& hr, bool payload) {
    auto s = rt.table.find_as<MfSampleObject>(sample);
    if (!s) return false;
    const auto cells = s->buffers();
    std::vector<std::shared_ptr<MfBufferObject>> bufs;
    for (GuestAddr c : cells) {
        auto b = rt.table.find_as<MfBufferObject>(c);
        if (!b) return false;
        bufs.push_back(std::move(b));
    }
    out.time = s->sample_time();
    out.duration = s->sample_duration();
    out.clean_point = s->attrs.get_u32(MFSampleExtension_CleanPoint).value_or(0) != 0;
    out.discontinuity = s->attrs.get_u32(MFSampleExtension_Discontinuity).value_or(0) != 0;
    if (auto d = s->attrs.get_u64(MFSampleExtension_DecodeTimestamp)) out.decode_timestamp = static_cast<i64>(*d);
    out.buffer_count = static_cast<u32>(bufs.size());
    if (!payload) bufs.clear();
    for (auto& b : bufs) {
        GuestAddr data = 0;
        hr = b->lock(m, data);
        if (hr != kSOk) return true;
        const u32 len = b->current_length();
        const usize at = out.bytes.size();
        out.bytes.resize(at + len);
        const bool ok = len == 0 || m.memory().read_bytes(data, out.bytes.data() + at, len).is_ok();
        (void)b->unlock(m);
        if (!ok) {
            hr = kEPointer;
            return true;
        }
    }
    out.host_fast_path = true;
    hr = kSOk;
    return true;
}

}  // namespace

u32 mft_slot(MfIface iface, const char* method) {
    const u32 n = MfObjectTable::slot_count(iface);
    for (u32 i = 0; i < n; ++i)
        if (std::strcmp(MfObjectTable::slot_method_name(iface, i), method) == 0) return i;
    // A name missing from the generated table is a programming error (a typo
    // or a regenerated table that renamed the method). Dispatching slot 0
    // would call QueryInterface on a guest object with the wrong arguments.
    std::fprintf(stderr, "[vitreo] FATAL mft_slot: %s has no method %s\n",
                 MfObjectTable::interface_name(iface), method);
    std::abort();
}

u32 mft_read_input_sample(MfRuntime& rt, Marshaler& m, GuestAddr sample, MftInputSample& out, bool payload) {
    out = MftInputSample{};
    if (sample == 0) return kEPointer;
    u32 hr = kSOk;
    if (read_host(rt, m, sample, out, hr, payload)) return hr;

    Scratch s(rt, kScratchBytes);
    if (!s.ok()) return kEOutOfMemory;
    // GetSampleTime / GetSampleDuration: MF_E_NO_SAMPLE_TIMESTAMP /
    // MF_E_NO_SAMPLE_DURATION mean "not set".
    hr = call(rt, m, sample, MfIface::Sample, "GetSampleTime", {s.at(kOut0)});
    if (hr == kSOk) out.time = static_cast<i64>(m.read_u64(s.at(kOut0)).value_or(0));
    else if (hr != kMfENoSampleTimestamp) return hr;
    hr = call(rt, m, sample, MfIface::Sample, "GetSampleDuration", {s.at(kOut0)});
    if (hr == kSOk) out.duration = static_cast<i64>(m.read_u64(s.at(kOut0)).value_or(0));
    else if (hr != kMfENoSampleDuration) return hr;
    // IMFAttributes getters: MF_E_ATTRIBUTENOTFOUND means "not set"; any
    // other failure (MF_E_INVALIDTYPE for a key stored with another type
    // included) is returned to the caller.
    auto get_attr = [&](const MfGuid& key, const char* method, std::optional<u64>& v) -> u32 {
        v.reset();
        if (!write_guid(m, s.at(kGuidAt), key)) return kEOutOfMemory;
        (void)m.write_u64(s.at(kOut0), 0);
        const u32 r = call(rt, m, sample, MfIface::Sample, method, {s.at(kGuidAt), s.at(kOut0)});
        if (r == kMfEAttributeNotFound) return kSOk;
        if (r != kSOk) return r;
        v = std::strcmp(method, "GetUINT64") == 0 ? m.read_u64(s.at(kOut0)).value_or(0)
                                                  : m.read_u32(s.at(kOut0)).value_or(0);
        return kSOk;
    };
    std::optional<u64> v;
    if ((hr = get_attr(MFSampleExtension_CleanPoint, "GetUINT32", v)) != kSOk) return hr;
    out.clean_point = v.value_or(0) != 0;
    if ((hr = get_attr(MFSampleExtension_Discontinuity, "GetUINT32", v)) != kSOk) return hr;
    out.discontinuity = v.value_or(0) != 0;
    if ((hr = get_attr(MFSampleExtension_DecodeTimestamp, "GetUINT64", v)) != kSOk) return hr;
    if (v) out.decode_timestamp = static_cast<i64>(*v);
    (void)m.write_u32(s.at(kOut0), 0);
    hr = call(rt, m, sample, MfIface::Sample, "GetBufferCount", {s.at(kOut0)});
    if (hr != kSOk) return hr;
    out.buffer_count = m.read_u32(s.at(kOut0)).value_or(0);
    if (out.buffer_count == 0 || !payload) return kSOk;
    // The whole payload, as ConvertToContiguousBuffer presents it.
    (void)m.write_ptr(s.at(kOut0), 0);
    hr = call(rt, m, sample, MfIface::Sample, "ConvertToContiguousBuffer", {s.at(kOut0)});
    if (hr != kSOk) return hr;
    const GuestAddr buf = m.read_ptr(s.at(kOut0)).value_or(0);
    if (buf == 0) return kEPointer;
    (void)m.write_ptr(s.at(kOut0), 0);
    (void)m.write_u32(s.at(kOut1), 0);
    (void)m.write_u32(s.at(kOut2), 0);
    hr = call(rt, m, buf, MfIface::MediaBuffer, "Lock", {s.at(kOut0), s.at(kOut1), s.at(kOut2)});
    if (hr == kSOk) {
        const GuestAddr data = m.read_ptr(s.at(kOut0)).value_or(0);
        const u32 len = m.read_u32(s.at(kOut2)).value_or(0);
        out.bytes.resize(len);
        if (len && (data == 0 || m.memory().read_bytes(data, out.bytes.data(), len).is_err())) hr = kEPointer;
        (void)call(rt, m, buf, MfIface::MediaBuffer, "Unlock", {});
    }
    (void)rt.release(m, buf);
    return hr;
}

u32 MftOutputTarget::open(MfRuntime& rt, Marshaler& m, GuestAddr sample, MftOutputTarget& out) {
    out = MftOutputTarget{};
    out.m_rt = &rt;
    out.m_sample = sample;
    if (sample == 0) return kSOk;
    if (auto hs = rt.table.find_as<MfSampleObject>(sample)) {
        // GetBufferCount / GetBufferByIndex(0) / QI IMF2DBuffer /
        // GetMaxLength answered by the objects themselves.
        const auto cells = hs->buffers();
        if (cells.empty()) {
            out.m_count = 0;
            return kSOk;
        }
        auto hb = rt.table.find_as<MfBufferObject>(cells[0]);
        if (hb && hb->is_kind(MfKind::D3D9SurfaceBuffer)) {
            // A surface buffer: written through the surface (guest calls).
            out.m_count = static_cast<u32>(cells.size());
            out.m_surface = buffer_surface(rt, m, cells[0]);
            if (out.m_surface == 0) return kENoInterface;
            out.m_buffer = cells[0];
            rt.table.add_ref(cells[0]);
            return kSOk;
        }
        if (hb && !hb->query(IID_IMF2DBuffer)) {
            out.m_count = static_cast<u32>(cells.size());
            out.m_buffer = cells[0];
            out.m_max = hb->max_length();
            out.m_host_sample = std::move(hs);
            out.m_host_buffer = std::move(hb);
            return kSOk;
        }
    }
    Scratch s(rt, kScratchBytes);
    if (!s.ok()) return kEOutOfMemory;
    (void)m.write_u32(s.at(kOut0), 0);
    u32 hr = call(rt, m, sample, MfIface::Sample, "GetBufferCount", {s.at(kOut0)});
    if (hr != kSOk) return hr;
    out.m_count = m.read_u32(s.at(kOut0)).value_or(0);
    if (out.m_count == 0) return kSOk;
    (void)m.write_ptr(s.at(kOut0), 0);
    hr = call(rt, m, sample, MfIface::Sample, "GetBufferByIndex", {0, s.at(kOut0)});
    if (hr != kSOk) return hr;
    out.m_buffer = m.read_ptr(s.at(kOut0)).value_or(0);
    if (out.m_buffer == 0) return kEPointer;
    if (write_guid(m, s.at(kGuidAt), IID_IMF2DBuffer)) {
        (void)m.write_ptr(s.at(kOut1), 0);
        if (rt.query(m, out.m_buffer, s.at(kGuidAt), s.at(kOut1)) == kSOk)
            out.m_2d = m.read_ptr(s.at(kOut1)).value_or(0);
    }
    (void)m.write_u32(s.at(kOut2), 0);
    hr = call(rt, m, out.m_buffer, MfIface::MediaBuffer, "GetMaxLength", {s.at(kOut2)});
    if (hr != kSOk) {
        // A surface buffer has no length (recorded "surface buffer
        // GetMaxLength -> 80004001"): its surface, when it has one.
        if (out.m_2d == 0) out.m_surface = buffer_surface(rt, m, out.m_buffer);
        return out.m_surface ? kSOk : hr;
    }
    out.m_max = m.read_u32(s.at(kOut2)).value_or(0);
    return kSOk;
}

u32 MftOutputTarget::lock_surface(Marshaler& m, GuestAddr& data, i32& pitch) {
    Scratch s(*m_rt, 64);
    if (!s.ok()) return kEOutOfMemory;
    // D3DSURFACE_DESC: Format 0, Type 4, Usage 8, Pool 12, MultiSampleType 16,
    // MultiSampleQuality 20, Width 24, Height 28.
    if (const u32 hr = vcall(*m_rt, m, m_surface, kSurfGetDesc, {s.at(0)}); hr != kSOk) return hr;
    const u32 format = m.read_u32(s.at(0)).value_or(0);
    const u32 w = m.read_u32(s.at(24)).value_or(0), h = m.read_u32(s.at(28)).value_or(0);
    m_surface_w = w;
    m_surface_h = h;
    // D3DLOCKED_RECT {INT Pitch; void* pBits}.
    const GuestAddr lr = s.at(32);
    (void)m.write_u32(lr, 0);
    (void)m.write_ptr(lr + (m.cpu_is_64bit() ? 8 : 4), 0);
    if (const u32 hr = vcall(*m_rt, m, m_surface, kSurfLockRect, {lr, 0, 0}); hr != kSOk) return hr;
    pitch = static_cast<i32>(m.read_u32(lr).value_or(0));
    data = m.read_ptr(lr + (m.cpu_is_64bit() ? 8 : 4)).value_or(0);
    // The subtype of a D3DFORMAT is the base GUID with Data1 = the format
    // (Learn "Video Subtype GUIDs").
    MfGuid sub = mfguid::MFVideoFormat_RGB32;
    sub.data1 = format;
    const auto pf = mft_pixel_format_of(sub);
    u64 total = 0;
    vitreo::media::PixelImage img;
    m_max = 0;
    if (pf && pitch > 0 && vitreo::media::pixel_layout(*pf, w, h, pitch, nullptr, img, &total) && total <= 0xFFFFFFFFull)
        m_max = static_cast<u32>(total);
    return kSOk;
}

u32 MftOutputTarget::lock(Marshaler& m, GuestAddr& data, i32& pitch) {
    data = 0;
    pitch = 0;
    if (!m_buffer) return kEPointer;
    if (m_host_buffer) return m_host_buffer->lock(m, data);
    if (m_surface) return lock_surface(m, data, pitch);
    Scratch s(*m_rt, kScratchBytes);
    if (!s.ok()) return kEOutOfMemory;
    (void)m.write_ptr(s.at(kOut0), 0);
    (void)m.write_u32(s.at(kOut1), 0);
    if (m_2d) {
        const u32 hr = call(*m_rt, m, m_2d, MfIface::Buffer2D, "Lock2D", {s.at(kOut0), s.at(kOut1)});
        if (hr != kSOk) return hr;
        data = m.read_ptr(s.at(kOut0)).value_or(0);
        pitch = static_cast<i32>(m.read_u32(s.at(kOut1)).value_or(0));
        return kSOk;
    }
    (void)m.write_u32(s.at(kOut2), 0);
    const u32 hr = call(*m_rt, m, m_buffer, MfIface::MediaBuffer, "Lock", {s.at(kOut0), s.at(kOut1), s.at(kOut2)});
    if (hr != kSOk) return hr;
    data = m.read_ptr(s.at(kOut0)).value_or(0);
    return kSOk;
}

u32 MftOutputTarget::unlock(Marshaler& m, u32 written) {
    if (!m_buffer) return kEPointer;
    if (m_host_buffer) {
        const u32 set = m_host_buffer->set_current_length(written);
        const u32 un = m_host_buffer->unlock(m);
        return set != kSOk ? set : un;
    }
    if (m_surface) return vcall(*m_rt, m, m_surface, kSurfUnlockRect, {});
    const u32 set = call(*m_rt, m, m_buffer, MfIface::MediaBuffer, "SetCurrentLength", {written});
    const u32 un = m_2d ? call(*m_rt, m, m_2d, MfIface::Buffer2D, "Unlock2D", {})
                        : call(*m_rt, m, m_buffer, MfIface::MediaBuffer, "Unlock", {});
    return set != kSOk ? set : un;
}

u32 MftOutputTarget::set_time(Marshaler& m, std::optional<i64> t, std::optional<i64> d) {
    if (!m_sample) return kEPointer;
    if (m_host_sample) {
        if (t) m_host_sample->set_sample_time(*t);
        if (d) m_host_sample->set_sample_duration(*d);
        return kSOk;
    }
    if (t) {
        const u32 hr = call64(*m_rt, m, m_sample, MfIface::Sample, "SetSampleTime", static_cast<u64>(*t));
        if (hr != kSOk) return hr;
    }
    if (d) return call64(*m_rt, m, m_sample, MfIface::Sample, "SetSampleDuration", static_cast<u64>(*d));
    return kSOk;
}

u32 MftOutputTarget::set_u32_attribute(Marshaler& m, const MfGuid& key, u32 v) {
    if (m_host_sample) {
        m_host_sample->attrs.set_u32(m, key, v);
        return kSOk;
    }
    Scratch s(*m_rt, kScratchBytes);
    if (!s.ok() || !write_guid(m, s.at(kGuidAt), key)) return kEOutOfMemory;
    return call(*m_rt, m, m_sample, MfIface::Sample, "SetUINT32", {s.at(kGuidAt), v});
}

u32 MftOutputTarget::set_u64_attribute(Marshaler& m, const MfGuid& key, u64 v) {
    if (m_host_sample) {
        m_host_sample->attrs.set_u64(m, key, v);
        return kSOk;
    }
    Scratch s(*m_rt, kScratchBytes);
    if (!s.ok() || !write_guid(m, s.at(kGuidAt), key)) return kEOutOfMemory;
    return call64(*m_rt, m, m_sample, MfIface::Sample, "SetUINT64", v, s.at(kGuidAt));
}

u32 MftOutputTarget::delete_attribute(Marshaler& m, const MfGuid& key) {
    if (m_host_sample) {
        m_host_sample->attrs.erase(m, key);
        return kSOk;
    }
    Scratch s(*m_rt, kScratchBytes);
    if (!s.ok() || !write_guid(m, s.at(kGuidAt), key)) return kEOutOfMemory;
    return call(*m_rt, m, m_sample, MfIface::Sample, "DeleteItem", {s.at(kGuidAt)});
}

void MftOutputTarget::close(Marshaler& m) {
    if (!m_rt) return;
    if (m_host_buffer) {
        m_host_buffer.reset();
        m_host_sample.reset();
        m_buffer = 0;
        return;
    }
    if (m_2d) (void)m_rt->release(m, m_2d);
    if (m_surface) (void)m_rt->release(m, m_surface);
    if (m_buffer) (void)m_rt->release(m, m_buffer);
    m_2d = m_surface = m_buffer = 0;
}

MftSampleFields mft_sample_fields(MfRuntime& rt, Marshaler& m, GuestAddr sample, bool type_interlaced, u32 type_mode) {
    std::optional<u32> s_interlaced, s_bff;
    if (auto so = rt.table.find_as<MfSampleObject>(sample)) {
        s_interlaced = so->attrs.get_u32(MFSampleExtension_Interlaced);
        s_bff = so->attrs.get_u32(MFSampleExtension_BottomFieldFirst);
    } else if (const GuestAddr scratch = sample != 0 ? rt.task_alloc(24) : 0) {
        auto get = [&](const MfGuid& key) -> std::optional<u32> {
            if (m.memory().write_bytes(scratch, reinterpret_cast<const u8*>(&key), 16).is_err()) return std::nullopt;
            const u64 args[3] = {sample, scratch, scratch + 16};
            if (rt.call(m, sample, mft_slot(MfIface::Sample, "GetUINT32"), args, 3) != 0) return std::nullopt;
            return m.read_u32(scratch + 16).value_or(0);
        };
        s_interlaced = get(MFSampleExtension_Interlaced);
        s_bff = get(MFSampleExtension_BottomFieldFirst);
        rt.task_free(scratch);
    }
    MftSampleFields f;
    f.interlaced = s_interlaced ? *s_interlaced != 0 : type_interlaced;
    f.bottom_first = s_bff ? *s_bff != 0 : type_mode == 4;  // MFVideoInterlace_FieldInterleavedLowerFirst
    return f;
}

}  // namespace vitreo::winapi::mft

// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_descriptors.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 MF_E_INVALIDMEDIATYPE_HR = 0xC00D36B4u;
constexpr u32 MF_E_NO_MORE_TYPES_HR = 0xC00D36B9u;
constexpr u32 MF_E_NOT_INITIALIZED_HR = 0xC00D36B6u;
// IMFMediaType::IsEqual flags (mfobjects.h) a supported type must share.
constexpr u32 kSupportedFlags = 0x1u | 0x2u | 0x4u;  // MAJOR_TYPES | FORMAT_TYPES | FORMAT_DATA
constexpr u32 kSerialMagic = 0x31445056u;           // "VPD1" (Vitreo layout; Learn: opaque)

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }


/// IsEqual flags of @p a against @p b (Vitreo types directly, a guest type
/// through its IsEqual).
u32 equal_flags(MfRuntime& rt, Marshaler& m, GuestAddr a, GuestAddr b, u32& flags) {
    auto ta = rt.table.find_as<MfAttributeObject>(a);
    auto tb = rt.table.find_as<MfAttributeObject>(b);
    if (ta && tb) return mf_media_type_equal_flags(ta->attrs.items(), tb->attrs.items(), flags);
    const GuestAddr stage = rt.task_alloc(4);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    (void)m.write_u32(stage, 0);
    const u64 args[3] = {a, b, stage};
    const u32 hr = rt.call(m, a, 35, args, 3);
    flags = m.read_u32(stage).value_or(0);
    rt.task_free(stage);
    return hr;
}

struct Writer {
    std::vector<u8> b;
    void u32v(u32 v) { const usize at = b.size(); b.resize(at + 4); std::memcpy(b.data() + at, &v, 4); }
    void bytes(const std::vector<u8>& v) { u32v(static_cast<u32>(v.size())); b.insert(b.end(), v.begin(), v.end()); }
};
struct Reader {
    const std::vector<u8>& b;
    usize at{0};
    bool ok{true};
    u32 u32v() {
        if (at + 4 > b.size()) { ok = false; return 0; }
        u32 v;
        std::memcpy(&v, b.data() + at, 4);
        at += 4;
        return v;
    }
    std::vector<u8> bytes() {
        const u32 n = u32v();
        if (!ok || at + n > b.size()) { ok = false; return {}; }
        std::vector<u8> v(b.begin() + at, b.begin() + at + n);
        at += n;
        return v;
    }
};

/// Attribute blob of a Vitreo attribute object, staged through guest task
/// memory (the store's blob functions work on guest memory).
bool blob_of(MfRuntime& rt, Marshaler& m, MfAttributeStore& st, std::vector<u8>& out) {
    const u32 size = st.blob_size();
    const GuestAddr stage = rt.task_alloc(size);
    if (stage == 0) return false;
    bool ok = !failed(st.to_blob(m, stage, size));
    out.resize(size);
    ok = ok && m.memory().read_bytes(stage, out.data(), size).is_ok();
    rt.task_free(stage);
    return ok;
}
bool from_blob(MfRuntime& rt, Marshaler& m, MfAttributeStore& st, const std::vector<u8>& in) {
    const GuestAddr stage = rt.task_alloc(in.empty() ? 1 : in.size());
    if (stage == 0) return false;
    bool ok = in.empty() || m.memory().write_bytes(stage, in.data(), in.size()).is_ok();
    ok = ok && !failed(st.from_blob(m, stage, static_cast<u32>(in.size())));
    rt.task_free(stage);
    return ok;
}

} // namespace

// ---------------------------------------------------------------------------
// IMFStreamDescriptor + IMFMediaTypeHandler
// ---------------------------------------------------------------------------

std::optional<MfIface> MfStreamDescriptorObject::query(const MfGuid& iid) const {
    // Recorded: the descriptor answers IMFMediaTypeHandler and the handler
    // answers IMFStreamDescriptor and IMFAttributes: one object.
    if (iid == MfObjectTable::iid(MfIface::StreamDescriptor) || iid == MfObjectTable::iid(MfIface::Attributes)) {
        return MfIface::StreamDescriptor;
    }
    if (iid == MfObjectTable::iid(MfIface::MediaTypeHandler)) return MfIface::MediaTypeHandler;
    return std::nullopt;
}

std::vector<GuestAddr> MfStreamDescriptorObject::types() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_types;
}

GuestAddr MfStreamDescriptorObject::current() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_current;
}

void MfStreamDescriptorObject::on_final_release(Marshaler& m) {
    std::vector<GuestAddr> drop;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        drop.swap(m_types);
        drop.push_back(m_current);
        m_current = 0;
    }
    for (GuestAddr t : drop) (void)m_rt.release(m, t);  // recorded refcount back after release
    MfAttributeObject::on_final_release(m);
}

u64 MfStreamDescriptorObject::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface == MfIface::MediaTypeHandler) return call_handler(slot, m);
    if (slot < 33) return attrs.dispatch(slot, m);
    switch (slot) {
        case 33: // GetStreamIdentifier(DWORD*)
            return m.write_u32(m.arg_ptr(1), m_id).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 34: { // GetMediaTypeHandler(IMFMediaTypeHandler**)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_INVALIDARG_HR;  // recorded "GetMediaTypeHandler(NULL) -> 80070057"
            auto self = m_rt.table.find(m.arg_ptr(0));
            if (!self) return E_POINTER_HR;
            const GuestAddr cell = m_rt.table.cell_for(m, self->object, MfIface::MediaTypeHandler);
            if (cell == 0) return E_OUTOFMEMORY_HR;
            (void)m_rt.table.add_ref(cell);
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;  // recorded "twice: same"
        }
        default:
            return E_NOTIMPL_HR;
    }
}

u64 MfStreamDescriptorObject::call_handler(u32 slot, Marshaler& m) {
    switch (slot) {
        case 3: { // IsMediaTypeSupported(IMFMediaType*, IMFMediaType** ppMediaType)
            const GuestAddr type = m.arg_ptr(1);
            const GuestAddr pp = m.arg_ptr(2);
            if (type == 0) return E_POINTER_HR;  // recorded
            if (pp != 0) (void)m.write_ptr(pp, 0);  // recorded "null" on success and failure
            for (GuestAddr t : types()) {
                u32 flags = 0;
                (void)equal_flags(m_rt, m, type, t, flags);
                if ((flags & kSupportedFlags) == kSupportedFlags) return S_OK_HR;  // recorded exact and partial
            }
            return MF_E_INVALIDMEDIATYPE_HR;  // recorded mismatched subtype
        }
        case 4: // GetMediaTypeCount(DWORD*)
            return m.write_u32(m.arg_ptr(1), static_cast<u32>(types().size())).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 5: { // GetMediaTypeByIndex(DWORD, IMFMediaType**)
            const u32 i = m.arg32(1);
            const GuestAddr out = m.arg_ptr(2);
            const auto list = types();
            if (i >= list.size()) return MF_E_NO_MORE_TYPES_HR;  // recorded: out untouched
            if (out == 0) return E_POINTER_HR;
            m_rt.add_ref(m, list[i]);
            return m.write_ptr(out, list[i]).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 6: { // SetCurrentMediaType(IMFMediaType*): any type (recorded foreign -> S_OK)
            const GuestAddr type = m.arg_ptr(1);
            if (type == 0) return E_POINTER_HR;  // recorded
            m_rt.add_ref(m, type);
            GuestAddr old = 0;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                old = m_current;
                m_current = type;
            }
            (void)m_rt.release(m, old);  // recorded "other type refcount ... -> 1"
            return S_OK_HR;
        }
        case 7: { // GetCurrentMediaType(IMFMediaType**)
            const GuestAddr out = m.arg_ptr(1);
            const GuestAddr cur = current();
            if (cur == 0) return MF_E_NOT_INITIALIZED_HR;  // recorded: out untouched
            if (out == 0) return E_POINTER_HR;
            m_rt.add_ref(m, cur);
            return m.write_ptr(out, cur).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 8: { // GetMajorType(GUID*): the current type's, else the first type's (recorded)
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            GuestAddr t = current();
            if (t == 0) {
                const auto list = types();
                if (list.empty()) return MF_E_NOT_INITIALIZED_HR;
                t = list[0];
            }
            if (auto ours = m_rt.table.find_as<MfAttributeObject>(t)) {
                constexpr MfGuid MF_MT_MAJOR_TYPE =
                    mf_guid(0x48eba18e, 0xf8c9, 0x4687, 0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f);
                const auto g = ours->attrs.get_guid(MF_MT_MAJOR_TYPE);
                if (!g) return 0xC00D36E6u;  // MF_E_ATTRIBUTENOTFOUND, as IMFMediaType::GetMajorType
                return MfAttributeStore::write_guid(m, out, *g) ? S_OK_HR : E_POINTER_HR;
            }
            const u64 args[2] = {t, out};
            return m_rt.call(m, t, 33, args, 2);
        }
        default:
            return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// IMFPresentationDescriptor
// ---------------------------------------------------------------------------

std::optional<MfIface> MfPresentationDescriptorObject::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::PresentationDescriptor) || iid == MfObjectTable::iid(MfIface::Attributes)) {
        return MfIface::PresentationDescriptor;
    }
    return std::nullopt;
}

std::vector<MfPresentationDescriptorObject::Stream> MfPresentationDescriptorObject::streams() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_streams;
}

void MfPresentationDescriptorObject::on_final_release(Marshaler& m) {
    std::vector<Stream> drop;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        drop.swap(m_streams);
    }
    for (const Stream& s : drop) (void)m_rt.release(m, s.sd);
    MfAttributeObject::on_final_release(m);
}

u64 MfPresentationDescriptorObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    if (slot < 33) return attrs.dispatch(slot, m);
    switch (slot) {
        case 33: // GetStreamDescriptorCount(DWORD*)
            return m.write_u32(m.arg_ptr(1), static_cast<u32>(streams().size())).is_ok() ? S_OK_HR : E_POINTER_HR;
        case 34: { // GetStreamDescriptorByIndex(DWORD, BOOL*, IMFStreamDescriptor**)
            const u32 i = m.arg32(1);
            const GuestAddr psel = m.arg_ptr(2);
            const GuestAddr out = m.arg_ptr(3);
            Stream s;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (i >= m_streams.size()) return E_INVALIDARG_HR;  // recorded: outs untouched
                s = m_streams[i];
            }
            if (psel == 0 || out == 0) return E_POINTER_HR;
            (void)m.write_u32(psel, s.selected ? 1u : 0u);
            m_rt.add_ref(m, s.sd);
            return m.write_ptr(out, s.sd).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        case 35:   // SelectStream(DWORD)
        case 36: { // DeselectStream(DWORD)
            const u32 i = m.arg32(1);
            std::lock_guard<std::mutex> lock(m_mutex);
            if (i >= m_streams.size()) return E_INVALIDARG_HR;  // recorded
            m_streams[i].selected = slot == 35;
            return S_OK_HR;
        }
        case 37: { // Clone(IMFPresentationDescriptor**): attributes and selection
            // copied, the stream descriptors shared (recorded identity=same).
            const GuestAddr out = m.arg_ptr(1);
            if (out == 0) return E_POINTER_HR;
            std::vector<Stream> copy = streams();
            for (const Stream& s : copy) m_rt.add_ref(m, s.sd);
            auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(copy));
            pd->attrs.assign(m, attrs.items());
            const GuestAddr cell = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
            if (cell == 0) {
                pd->on_final_release(m);
                return E_OUTOFMEMORY_HR;
            }
            return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
        }
        default:
            return E_NOTIMPL_HR;
    }
}

// ---------------------------------------------------------------------------
// Factories and serialisation
// ---------------------------------------------------------------------------

u32 MfDescriptors::create_stream_descriptor(Marshaler& m, u32 id, u32 count, GuestAddr types, GuestAddr out) {
    if (out == 0) {
        (void)m.raise_access_violation(true, 0);  // recorded "(NULL out): exception c0000005"
        return E_POINTER_HR;
    }
    // Recorded: no types is E_INVALIDARG with *ppDescriptor untouched.
    if (count == 0 || types == 0) return E_INVALIDARG_HR;
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
    std::vector<GuestAddr> list;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr t = static_cast<GuestAddr>(m.read_ptr(types + i * ptr).value_or(0));
        if (t == 0) return E_INVALIDARG_HR;
        list.push_back(t);
    }
    for (GuestAddr t : list) m_rt.add_ref(m, t);  // recorded type refcount +1
    auto sd = std::make_shared<MfStreamDescriptorObject>(m_rt, id, std::move(list));
    const GuestAddr cell = m_rt.table.create(m, sd, MfIface::StreamDescriptor);
    if (cell == 0) {
        sd->on_final_release(m);
        return E_OUTOFMEMORY_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

u32 MfDescriptors::create_presentation_descriptor(Marshaler& m, u32 count, GuestAddr sds, GuestAddr out) {
    if (count != 0 && sds == 0) {
        (void)m.raise_access_violation(false, 0);  // recorded "(2, NULL): exception c0000005"
        return E_POINTER_HR;
    }
    if (out == 0) return E_POINTER_HR;
    const GuestAddr ptr = m.cpu_is_64bit() ? 8u : 4u;
    std::vector<MfPresentationDescriptorObject::Stream> streams;
    for (u32 i = 0; i < count; ++i) {
        const GuestAddr sd = static_cast<GuestAddr>(m.read_ptr(sds + i * ptr).value_or(0));
        if (sd == 0) return E_INVALIDARG_HR;
        streams.push_back({sd, false});  // recorded: every stream starts deselected
    }
    for (const auto& s : streams) m_rt.add_ref(m, s.sd);  // recorded refcount +1
    auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(streams));
    const GuestAddr cell = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
    if (cell == 0) {
        pd->on_final_release(m);
        return E_OUTOFMEMORY_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

namespace {

/// The serialised form of any IMFAttributes (Vitreo's or the guest's).
bool blob_of_any(MfRuntime& rt, Marshaler& m, GuestAddr attrs, std::vector<u8>& out, u32& hr) {
    auto items = MfAttributeStore::read_any(rt, m, attrs, hr);
    if (!items) return false;
    MfAttributeStore staged(rt);
    for (const auto& it : *items) staged.set(m, it);
    const bool ok = blob_of(rt, m, staged, out);
    staged.clear(m);
    if (!ok) hr = E_OUTOFMEMORY_HR;
    return ok;
}

/// One [out] slot call on a guest interface: @p slot(self, extra..., &out).
/// The DWORD or interface pointer written; 0 when the call failed.
u32 out_call(MfRuntime& rt, Marshaler& m, GuestAddr self, u32 slot, std::vector<u64> extra, u64& value, bool ptr,
             GuestAddr stage) {
    (void)m.write_u64(stage, 0);
    std::vector<u64> args{self};
    args.insert(args.end(), extra.begin(), extra.end());
    args.push_back(stage);
    const u32 hr = rt.call(m, self, slot, args.data(), args.size());
    value = ptr ? m.read_ptr(stage).value_or(0) : m.read_u32(stage).value_or(0);
    return hr;
}

} // namespace

u32 MfDescriptors::serialize(Marshaler& m, GuestAddr pd_cell, GuestAddr cb_out, GuestAddr data_out) {
    if (cb_out == 0 || data_out == 0) return E_POINTER_HR;
    // Learn MFSerializePresentationDescriptor takes any
    // IMFPresentationDescriptor: Vitreo's objects are read directly, a
    // guest's (and its stream descriptors, handlers and media types) through
    // their vtables: GetStreamDescriptorCount / ByIndex, GetStreamIdentifier,
    // GetMediaTypeHandler, GetMediaTypeCount / ByIndex, GetCurrentMediaType.
    enum : u32 { kSdCount = 33, kSdByIndex = 34, kSdId = 33, kSdHandler = 34, kMthCount = 4, kMthByIndex = 5,
                 kMthCurrent = 7 };
    const GuestAddr stage = m_rt.task_alloc(16);
    if (stage == 0) return E_OUTOFMEMORY_HR;
    struct Owned {  // interface pointers this call obtained and must release
        MfRuntime& rt;
        Marshaler& m;
        std::vector<GuestAddr> v;
        ~Owned() { for (GuestAddr p : v) (void)rt.release(m, p); }
    } owned{m_rt, m, {}};
    struct StageFree { MfRuntime& rt; GuestAddr p; ~StageFree() { rt.task_free(p); } } stage_free{m_rt, stage};
    u32 hr = S_OK_HR;
    Writer w;
    w.u32v(kSerialMagic);
    std::vector<u8> blob;
    if (!blob_of_any(m_rt, m, pd_cell, blob, hr)) return hr;
    w.bytes(blob);
    struct StreamRef { GuestAddr sd; bool selected; };
    std::vector<StreamRef> streams;
    if (auto pd = m_rt.table.find_as<MfPresentationDescriptorObject>(pd_cell)) {
        for (const auto& s : pd->streams()) streams.push_back({s.sd, s.selected});
    } else {
        u64 n = 0;
        if (hr = out_call(m_rt, m, pd_cell, kSdCount, {}, n, false, stage); failed(hr)) return hr;
        for (u32 i = 0; i < n; ++i) {
            // GetStreamDescriptorByIndex(DWORD, BOOL* pfSelected, IMFStreamDescriptor**)
            (void)m.write_u64(stage, 0);
            (void)m.write_u64(stage + 8, 0);
            const u64 args[4] = {pd_cell, i, stage, stage + 8};
            if (hr = m_rt.call(m, pd_cell, kSdByIndex, args, 4); failed(hr)) return hr;
            const GuestAddr sd = static_cast<GuestAddr>(m.read_ptr(stage + 8).value_or(0));
            owned.v.push_back(sd);
            streams.push_back({sd, m.read_u32(stage).value_or(0) != 0});
        }
    }
    w.u32v(static_cast<u32>(streams.size()));
    for (const auto& s : streams) {
        u32 id = 0;
        std::vector<GuestAddr> types;
        GuestAddr cur = 0;
        if (auto sd = m_rt.table.find_as<MfStreamDescriptorObject>(s.sd)) {
            id = sd->id();
            types = sd->types();
            cur = sd->current();
        } else {
            u64 v = 0;
            if (hr = out_call(m_rt, m, s.sd, kSdId, {}, v, false, stage); failed(hr)) return hr;
            id = static_cast<u32>(v);
            if (hr = out_call(m_rt, m, s.sd, kSdHandler, {}, v, true, stage); failed(hr)) return hr;
            const GuestAddr handler = static_cast<GuestAddr>(v);
            owned.v.push_back(handler);
            u64 nt = 0;
            if (hr = out_call(m_rt, m, handler, kMthCount, {}, nt, false, stage); failed(hr)) return hr;
            for (u32 k = 0; k < nt; ++k) {
                if (hr = out_call(m_rt, m, handler, kMthByIndex, {k}, v, true, stage); failed(hr)) return hr;
                owned.v.push_back(static_cast<GuestAddr>(v));
                types.push_back(static_cast<GuestAddr>(v));
            }
            // MF_E_NOT_INITIALIZED (no current type) is not a failure here.
            if (!failed(out_call(m_rt, m, handler, kMthCurrent, {}, v, true, stage)) && v != 0) {
                owned.v.push_back(static_cast<GuestAddr>(v));
                cur = static_cast<GuestAddr>(v);
            }
        }
        w.u32v(id);
        w.u32v(s.selected ? 1u : 0u);
        if (!blob_of_any(m_rt, m, s.sd, blob, hr)) return hr;
        w.bytes(blob);
        w.u32v(static_cast<u32>(types.size()));
        for (GuestAddr t : types) {
            if (!blob_of_any(m_rt, m, t, blob, hr)) return hr;
            w.bytes(blob);
        }
        if (cur == 0) {
            w.u32v(0);
        } else {
            w.u32v(1);
            if (!blob_of_any(m_rt, m, cur, blob, hr)) return hr;
            w.bytes(blob);
        }
    }
    const GuestAddr data = m_rt.task_alloc(w.b.size());
    if (data == 0) return E_OUTOFMEMORY_HR;
    if (m.memory().write_bytes(data, w.b.data(), w.b.size()).is_err() ||
        m.write_u32(cb_out, static_cast<u32>(w.b.size())).is_err() || m.write_ptr(data_out, data).is_err()) {
        m_rt.task_free(data);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

u32 MfDescriptors::deserialize(Marshaler& m, u32 cb, GuestAddr data, GuestAddr out) {
    if (out == 0 || (cb != 0 && data == 0)) return E_POINTER_HR;
    std::vector<u8> raw(cb);
    if (cb != 0 && m.memory().read_bytes(data, raw.data(), cb).is_err()) return E_POINTER_HR;
    Reader r{raw};
    if (r.u32v() != kSerialMagic || !r.ok) return E_INVALIDARG_HR;  // recorded "size 4" / truncated
    struct StreamData {
        u32 id, selected;
        std::vector<u8> attrs;
        std::vector<std::vector<u8>> types;
        bool has_current;
        std::vector<u8> current;
    };
    const std::vector<u8> pd_attrs = r.bytes();
    const u32 n = r.u32v();
    std::vector<StreamData> sds;
    for (u32 i = 0; r.ok && i < n; ++i) {
        StreamData s;
        s.id = r.u32v();
        s.selected = r.u32v();
        s.attrs = r.bytes();
        const u32 nt = r.u32v();
        for (u32 k = 0; r.ok && k < nt; ++k) s.types.push_back(r.bytes());
        s.has_current = r.u32v() != 0;
        if (s.has_current) s.current = r.bytes();
        sds.push_back(std::move(s));
    }
    if (!r.ok || r.at != raw.size()) return E_INVALIDARG_HR;  // recorded "truncated by 1 -> 80070057"
    // Build fresh objects (recorded identity=other on the round trip).
    const auto new_type = [&](const std::vector<u8>& blob) -> GuestAddr {
        auto mt = std::make_shared<MfMediaTypeObject>(m_rt);
        if (!from_blob(m_rt, m, mt->attrs, blob)) return 0;
        return m_rt.table.create(m, mt, MfIface::MediaType);
    };
    std::vector<MfPresentationDescriptorObject::Stream> streams;
    u32 hr = S_OK_HR;
    for (const auto& s : sds) {
        std::vector<GuestAddr> types;
        for (const auto& tb : s.types) {
            const GuestAddr t = new_type(tb);
            if (t == 0) { hr = E_INVALIDARG_HR; break; }
            types.push_back(t);  // the descriptor takes the creation reference
        }
        auto sd = std::make_shared<MfStreamDescriptorObject>(m_rt, s.id, types);
        const GuestAddr cell = m_rt.table.create(m, sd, MfIface::StreamDescriptor);
        if (cell == 0 || failed(hr) || !from_blob(m_rt, m, sd->attrs, s.attrs)) {
            if (cell != 0) (void)m_rt.table.release(m, cell);
            else sd->on_final_release(m);
            hr = E_INVALIDARG_HR;
            break;
        }
        if (s.has_current) {
            const GuestAddr cur = new_type(s.current);
            if (cur == 0) {
                (void)m_rt.table.release(m, cell);
                hr = E_INVALIDARG_HR;
                break;
            }
            sd->adopt_current(cur);  // the new type's creation reference
        }
        streams.push_back({cell, s.selected != 0});
    }
    if (failed(hr)) {
        for (const auto& s : streams) (void)m_rt.table.release(m, s.sd);
        return hr;
    }
    auto pd = std::make_shared<MfPresentationDescriptorObject>(m_rt, std::move(streams));
    const GuestAddr cell = m_rt.table.create(m, pd, MfIface::PresentationDescriptor);
    if (cell == 0) {
        pd->on_final_release(m);
        return E_OUTOFMEMORY_HR;
    }
    if (!from_blob(m_rt, m, pd->attrs, pd_attrs)) {
        (void)m_rt.table.release(m, cell);
        return E_INVALIDARG_HR;
    }
    return m.write_ptr(out, cell).is_ok() ? S_OK_HR : E_POINTER_HR;
}

} // namespace vitreo::winapi::mfplat

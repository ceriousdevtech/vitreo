// SPDX-License-Identifier: LGPL-2.1-only
//
// The mux stream managers. Contract and recordings: see mf_mux_stream.hpp.

#include "winapi/media/mfplat/mf_mux_stream.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_buffers.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"

#include <algorithm>
#include <mutex>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_ = 0;
constexpr u32 S_FALSE_ = 1;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_UNEXPECTED_ = 0x8000FFFFu;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 kInvalidRequest = 0xC00D36B2u;       // MF_E_INVALIDREQUEST
constexpr u32 kInvalidStreamNumber = 0xC00D36B3u;  // MF_E_INVALIDSTREAMNUMBER
constexpr u32 kInvalidIndex = 0xC00D36BFu;         // MF_E_INVALIDINDEX

// mfobjects.h / mfapi.h (recorded keys: "MFCreateMuxStreamAttributes(one type)
// {6ea542b0-...}", "MFCreateMuxStreamMediaType(one type) {13c78fb5-...}",
// "mux sample(two) attributes {8dcdee79-...}"; MFMediaType_MultiplexedFrames
// has the value of MF_DEVICESTREAM_MULTIPLEXED_MANAGER: "mux type major={6ea542b0-...}
// is MFMediaType_MultiplexedFrames=1").
constexpr MfGuid kDeviceStreamManager = mf_guid(0x6ea542b0, 0x281f, 0x4231, 0xa4, 0x64, 0xfe, 0x2f, 0x50, 0x22, 0x50, 0x1c);
constexpr MfGuid kMediaTypeManager = mf_guid(0x13c78fb5, 0xf275, 0x4ea0, 0xbb, 0x5f, 0x02, 0x49, 0x83, 0x2b, 0x0d, 0x6e);
constexpr MfGuid kSampleManager = mf_guid(0x8dcdee79, 0x6b5a, 0x4c45, 0x8d, 0xb9, 0x20, 0xb3, 0x95, 0xf0, 0x2f, 0xcf);
constexpr MfGuid kMultiplexedFrames = kDeviceStreamManager;

constexpr u32 kCollectionCount = 3, kCollectionGet = 4;    // IMFCollection
constexpr u32 kSampleGetTime = 35, kSampleGetDuration = 37;  // IMFSample (after IMFAttributes' 33)

/// A ULONGLONG by-value argument at @p i (x86: two stack slots, low first).
u64 arg_u64(const Marshaler& m, usize i) {
    if (m.cpu_is_64bit()) return m.arg(i);
    return (m.arg(i) & 0xFFFFFFFFull) | (m.arg(i + 1) << 32);
}

MfIface manager_iface(MfMuxKind k) {
    switch (k) {
        case MfMuxKind::Attributes: return MfIface::MuxStreamAttributesManager;
        case MfMuxKind::MediaType: return MfIface::MuxStreamMediaTypeManager;
        default: return MfIface::MuxStreamSampleManager;
    }
}

class MfMuxManagerObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::MuxStreamManager;
    MfMuxManagerObject(MfRuntime& rt, MfMuxKind kind, std::vector<GuestAddr> elements)
        : m_rt(rt), m_kind(kind), m_elements(std::move(elements)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        // "mux attributes manager QI: IMFAttributes=80004002 ...": its own interface only.
        const MfIface own = manager_iface(m_kind);
        if (iid == MfObjectTable::iid(own)) return own;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        (void)iface;
        const usize n = m_elements.size();
        switch (slot) {
            case 3: {  // GetStreamCount(DWORD*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_INVALIDARG_;  // "GetStreamCount(NULL) -> 80070057"
                return m.write_u32(p, static_cast<u32>(n)).is_ok() ? S_OK_ : E_POINTER_;
            }
            case 4: {  // GetAttributes / GetMediaType / GetSample(DWORD, I**)
                const u32 i = m.arg32(1);
                const GuestAddr pp = m.arg_ptr(2);
                if (pp == 0) return E_INVALIDARG_;  // "GetAttributes(0, NULL) -> 80070057"
                if (i >= n) {
                    (void)m.write_ptr(pp, 0);  // "GetAttributes(2) -> c00d36b3 out=null"
                    return kInvalidStreamNumber;
                }
                m_rt.add_ref(m, m_elements[i]);  // "GetAttributes(0) -> 00000000 same"
                return m.write_ptr(pp, m_elements[i]).is_ok() ? S_OK_ : E_POINTER_;
            }
            default: break;
        }
        if (m_kind == MfMuxKind::Sample && slot == 5) {
            // ULONGLONG GetStreamConfiguration(): "configuration=0x3" for two
            // samples, "0x7" for three, "0x0" for none.
            const u64 v = n >= 64 ? ~u64{0} : (u64{1} << n) - 1;
            m.set_return_i64(v);
            return v;
        }
        if (m_kind != MfMuxKind::MediaType) return E_NOTIMPL_;
        const u64 all = n >= 64 ? ~u64{0} : (u64{1} << n) - 1;
        std::lock_guard<std::mutex> lock(m_mutex);
        switch (slot) {
            case 5: {  // GetStreamConfigurationCount(DWORD*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_INVALIDARG_;
                return m.write_u32(p, static_cast<u32>(m_configs.size())).is_ok() ? S_OK_ : E_POINTER_;
            }
            case 6: {  // AddStreamConfiguration(ULONGLONG)
                const u64 mask = arg_u64(m, 1);
                if ((mask & ~all) != 0) return kInvalidRequest;  // "(0x4) -> c00d36b2" with two streams
                auto it = std::lower_bound(m_configs.begin(), m_configs.end(), mask);
                if (it != m_configs.end() && *it == mask) return S_FALSE_;  // "(0x3) again -> 00000001"
                m_configs.insert(it, mask);  // listed in ascending order: 0x0, 0x1, 0x2, 0x3
                return S_OK_;
            }
            case 7: {  // RemoveStreamConfiguration(ULONGLONG)
                const u64 mask = arg_u64(m, 1);
                auto it = std::lower_bound(m_configs.begin(), m_configs.end(), mask);
                if (it == m_configs.end() || *it != mask) return S_FALSE_;  // "(0x8) -> 00000001"
                m_configs.erase(it);
                return S_OK_;
            }
            case 8: {  // GetStreamConfiguration(DWORD, ULONGLONG*)
                const u32 i = m.arg32(1);
                const GuestAddr p = m.arg_ptr(2);
                if (p == 0) return E_INVALIDARG_;
                if (i >= m_configs.size()) {
                    (void)m.write_u64(p, 0);  // "GetStreamConfiguration(4) -> c00d36bf 0x0"
                    return kInvalidIndex;
                }
                return m.write_u64(p, m_configs[i]).is_ok() ? S_OK_ : E_POINTER_;
            }
            default: return E_NOTIMPL_;
        }
    }
    void on_final_release(Marshaler& m) override {
        for (GuestAddr e : m_elements) (void)m_rt.release(m, e);
        m_elements.clear();
    }

private:
    MfRuntime& m_rt;
    MfMuxKind m_kind;
    std::vector<GuestAddr> m_elements;  // one reference each
    std::mutex m_mutex;
    std::vector<u64> m_configs;  // sorted
};

/// The elements of @p coll, each QueryInterface'd for @p iid (one reference
/// each, released on failure).
u32 collect(MfRuntime& rt, Marshaler& m, GuestAddr coll, const MfGuid& iid, std::vector<GuestAddr>& out) {
    const GuestAddr sc = rt.task_alloc(40);
    if (sc == 0) return E_OUTOFMEMORY_;
    u32 hr = S_OK_;
    (void)m.write_u32(sc, 0);
    const u64 ca[2] = {coll, sc};
    hr = rt.call(m, coll, kCollectionCount, ca, 2);
    const u32 n = hr == S_OK_ ? m.read_u32(sc).value_or(0) : 0;
    (void)MfAttributeStore::write_guid(m, sc + 16, iid);
    for (u32 i = 0; hr == S_OK_ && i < n; ++i) {
        (void)m.write_ptr(sc + 8, 0);
        const u64 ga[3] = {coll, i, sc + 8};
        hr = rt.call(m, coll, kCollectionGet, ga, 3);
        if (hr != S_OK_) break;
        const GuestAddr e = static_cast<GuestAddr>(m.read_ptr(sc + 8).value_or(0));
        if (e == 0) {
            hr = E_UNEXPECTED_;  // "mux attributes(NULL element) -> 8000ffff"
            break;
        }
        (void)m.write_ptr(sc + 32, 0);
        hr = rt.query(m, e, sc + 16, sc + 32);  // "(non-attributes element) -> 80004002"
        (void)rt.release(m, e);
        if (hr != S_OK_) break;
        out.push_back(static_cast<GuestAddr>(m.read_ptr(sc + 32).value_or(0)));
    }
    rt.task_free(sc);
    if (hr != S_OK_) {
        for (GuestAddr e : out) (void)rt.release(m, e);
        out.clear();
    }
    return hr;
}

std::optional<i64> sample_i64(MfRuntime& rt, Marshaler& m, GuestAddr sample, u32 slot) {
    const GuestAddr p = rt.task_alloc(8);
    if (p == 0) return std::nullopt;
    const u64 a[2] = {sample, p};
    std::optional<i64> v;
    if (rt.call(m, sample, slot, a, 2) == S_OK_) v = static_cast<i64>(m.read_u64(p).value_or(0));
    rt.task_free(p);
    return v;
}

}  // namespace

u32 mf_create_mux_stream(MfPlatManager& mgr, Marshaler& m, MfMuxKind kind, GuestAddr collection, GuestAddr out) {
    MfRuntime& rt = mgr.runtime();
    if (collection == 0) return E_INVALIDARG_;  // "MFCreateMuxStreamAttributes(NULL) -> 80070057"
    if (out == 0) return E_POINTER_;
    const MfIface elem_iface = kind == MfMuxKind::Attributes  ? MfIface::Attributes
                               : kind == MfMuxKind::MediaType ? MfIface::MediaType
                                                              : MfIface::Sample;
    std::vector<GuestAddr> elems;
    u32 hr = collect(rt, m, collection, MfObjectTable::iid(elem_iface), elems);
    if (hr != S_OK_) return hr;
    std::optional<i64> time;
    i64 duration = 0;
    if (kind == MfMuxKind::Sample) {
        // "(500,3000)(100,1000) ... time=100 duration=3000"; "no time ...
        // time=-1 (none) duration=0".
        for (GuestAddr e : elems) {
            if (auto t = sample_i64(rt, m, e, kSampleGetTime)) time = time ? std::min(*time, *t) : *t;
            if (auto d = sample_i64(rt, m, e, kSampleGetDuration)) duration = std::max(duration, *d);
        }
    }
    auto manager = std::make_shared<MfMuxManagerObject>(rt, kind, std::move(elems));
    const GuestAddr cell = rt.table.create(m, manager, manager_iface(kind));
    if (cell == 0) return E_OUTOFMEMORY_;
    MfAttributeStore::Item item;
    item.vt = kVtUnknown;
    item.punk = cell;
    if (kind == MfMuxKind::Attributes) {
        auto a = std::make_shared<MfAttributeObject>(rt);
        item.key = kDeviceStreamManager;
        a->attrs.set(m, item);
        hr = mgr.publish(m, a, MfIface::Attributes, out);
    } else if (kind == MfMuxKind::MediaType) {
        auto t = std::make_shared<MfMediaTypeObject>(rt);
        item.key = kMediaTypeManager;
        t->attrs.set(m, item);
        t->attrs.set_guid(m, mfguid::MF_MT_MAJOR_TYPE, kMultiplexedFrames);
        hr = mgr.publish(m, t, MfIface::MediaType, out);
    } else {
        hr = mgr.samples().create(m, out);
        auto s = hr == S_OK_ ? mgr.samples().find(static_cast<GuestAddr>(m.read_ptr(out).value_or(0))) : nullptr;
        if (s) {
            item.key = kSampleManager;
            s->attrs.set(m, item);
            if (time) s->set_sample_time(*time);
            s->set_sample_duration(duration);
            // "buffers=1 length=8": one 8-byte memory buffer, current length 8.
            const GuestAddr bo = rt.task_alloc(8);
            if (bo != 0 && mgr.buffers().create_memory(m, 8, bo) == S_OK_) {
                const GuestAddr buf = static_cast<GuestAddr>(m.read_ptr(bo).value_or(0));
                if (auto b = mgr.buffers().find(buf)) (void)b->set_current_length(8);
                s->add_buffer(m, buf);
                (void)rt.release(m, buf);
            } else {
                hr = E_OUTOFMEMORY_;
            }
            if (bo != 0) rt.task_free(bo);
            if (hr != S_OK_) {
                (void)rt.release(m, static_cast<GuestAddr>(m.read_ptr(out).value_or(0)));
                (void)m.write_ptr(out, 0);
            }
        }
    }
    (void)rt.release(m, cell);  // the item's reference keeps the manager
    return hr;
}

}  // namespace vitreo::winapi::mfplat

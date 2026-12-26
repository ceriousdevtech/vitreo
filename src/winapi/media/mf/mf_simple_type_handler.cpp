// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_simple_type_handler.cpp
/// @brief mf.dll MFCreateSimpleTypeHandler: an IMFMediaTypeHandler holding one current type.

#include "winapi/media/mf/mf_simple_type_handler.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mf_guids.hpp"
#include "winapi/media/mfplat/mf_media_type_helpers.hpp"

#include <mutex>
#include <optional>

#include <array>

namespace vitreo::winapi::inline mf {

namespace {

constexpr u32 kSOk = 0;
constexpr u32 kEOutOfMemory = 0x8007000Eu;

}  // namespace

namespace {

constexpr u32 kEPointer = 0x80004003u, kEFail = 0x80004005u, kENotImpl = 0x80004001u;

class MfSimpleTypeHandlerObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::MediaTypeHandler;
    explicit MfSimpleTypeHandlerObject(MfPlatManager& mgr) : m_mgr(mgr), m_rt(mgr.runtime()) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == mfsession::IID_IMFMediaTypeHandler) return MfIface::MediaTypeHandler;
        return std::nullopt;  // recorded "sth QI IMFAttributes / ... -> 80004002"
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        if (iface != MfIface::MediaTypeHandler) return kENotImpl;
        switch (slot) {
            case 3: return supported(m, m.arg_ptr(1), m.arg_ptr(2));
            case 4: {  // GetMediaTypeCount(DWORD*): recorded 1 with or without a type
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return kEPointer;
                return m.write_u32(p, 1).is_ok() ? kSOk : kEPointer;
            }
            case 5: {  // GetMediaTypeByIndex(DWORD, IMFMediaType**)
                const u32 i = static_cast<u32>(m.arg(1));
                const GuestAddr out = m.arg_ptr(2);
                if (out == 0) return kEPointer;
                if (i != 0) return mfsession::kMF_E_NO_MORE_TYPES;  // recorded "(1) -> c00d36b9 unchanged"
                const GuestAddr t = current(m);
                if (t == 0) {
                    // Recorded "empty GetMediaTypeByIndex(0) -> exception": the
                    // handler AddRefs its NULL current type.
                    (void)m.write_ptr(out, 0);
                    (void)m.raise_access_violation(false, 0);
                    return kSOk;
                }
                if (m.write_ptr(out, t).is_err()) {
                    (void)m_rt.release(m, t);
                    return kEPointer;
                }
                return kSOk;  // recorded "typed GetMediaTypeByIndex(0) -> 00000000 same"
            }
            case 6: {  // SetCurrentMediaType(IMFMediaType*): any type, NULL clears
                const GuestAddr t = m.arg_ptr(1);
                if (t) m_rt.add_ref(m, t);
                GuestAddr old = 0;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    old = m_current;
                    m_current = t;
                }
                (void)m_rt.release(m, old);
                return kSOk;
            }
            case 7: {  // GetCurrentMediaType(IMFMediaType**); recorded "empty -> 00000000 null"
                const GuestAddr out = m.arg_ptr(1);
                if (out == 0) return kEPointer;
                const GuestAddr t = current(m);
                if (m.write_ptr(out, t).is_err()) {
                    (void)m_rt.release(m, t);
                    return kEPointer;
                }
                return kSOk;
            }
            case 8: {  // GetMajorType(GUID*)
                const GuestAddr out = m.arg_ptr(1);
                if (out == 0) return kEPointer;
                const GuestAddr t = current(m);
                if (t == 0) return mfsession::kMF_E_NOT_INITIALIZED;  // recorded "empty -> c00d36b6"
                u32 hr = kSOk;
                auto items = m_mgr.types().read_type(m, t, hr);
                (void)m_rt.release(m, t);
                if (!items) return hr;
                for (const auto& it : *items)
                    if (it.key == mfguid::MF_MT_MAJOR_TYPE && it.vt == kVtClsid)
                        return MfAttributeStore::write_guid(m, out, it.guid) ? kSOk : kEPointer;
                return mfsession::kMF_E_ATTRIBUTENOTFOUND;  // recorded "no major -> c00d36e6"
            }
            default: return kENotImpl;
        }
    }
    void on_final_release(Marshaler& m) override {
        GuestAddr t = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            t = m_current;
            m_current = 0;
        }
        (void)m_rt.release(m, t);
    }

private:
    /// The current type with one reference, or 0.
    GuestAddr current(Marshaler& m) {
        GuestAddr t = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            t = m_current;
            if (t && m_rt.table.find(t)) (void)m_rt.table.add_ref(t);
        }
        if (t && !m_rt.table.find(t)) m_rt.add_ref(m, t);
        return t;
    }
    u32 supported(Marshaler& m, GuestAddr type, GuestAddr closest) {
        const GuestAddr cur = current(m);
        // Recorded "empty -> c00d36bb closest unchanged".
        if (cur == 0) return mfsession::kMF_E_UNEXPECTED;
        if (closest) (void)m.write_ptr(closest, 0);  // recorded "closest null"
        u32 out = kEFail;
        if (type == 0) {
            // Recorded "IsMediaTypeSupported(NULL) typed: exception c0000005".
            (void)m.raise_access_violation(false, 0);
            out = kSOk;
        } else {
            u32 hr = kSOk;
            auto cand = m_mgr.types().read_type(m, type, hr);
            auto have = cand ? m_mgr.types().read_type(m, cur, hr) : std::nullopt;
            // Recorded "an equal copy / + ALL_SAMPLES_INDEPENDENT -> 0",
            // "NV12 320x240 / YUY2 / major only / audio PCM -> 80004005".
            if (!cand || !have) out = hr != kSOk ? hr : kEFail;
            else out = mfconv::compare_full_to_partial(*cand, *have) ? kSOk : kEFail;
        }
        (void)m_rt.release(m, cur);
        return out;
    }

    MfPlatManager& m_mgr;
    MfRuntime& m_rt;
    std::mutex m_mutex;
    GuestAddr m_current{0};  ///< one reference
};

} // namespace

u32 mf_create_simple_type_handler(MfPlatManager& mgr, Marshaler& m, GuestAddr out) {
    if (out == 0) return kEPointer;  // recorded "MFCreateSimpleTypeHandler(NULL) -> 80004003"
    MfRuntime& rt = mgr.runtime();
    const GuestAddr cell = rt.table.create(m, std::make_shared<MfSimpleTypeHandlerObject>(mgr), MfIface::MediaTypeHandler);
    if (cell == 0) return kEOutOfMemory;
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return kEPointer;
    }
    return kSOk;
}

}  // namespace vitreo::winapi::mf

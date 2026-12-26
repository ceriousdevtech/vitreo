// SPDX-License-Identifier: LGPL-2.1-only
//
// The media extension activate. Contract and recordings: see
// mf_extension_activate.hpp.

#include "winapi/media/mfplat/mf_extension_activate.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_services.hpp"
#include "winapi/media/mfplat/mf_transform_guids.hpp"

#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace vitreo::winapi::inline mfplat {

namespace {

constexpr u32 S_OK_ = 0;
constexpr u32 S_FALSE_ = 1;
constexpr u32 E_INVALIDARG_ = 0x80070057u;
constexpr u32 E_POINTER_ = 0x80004003u;
constexpr u32 E_NOTIMPL_ = 0x80004001u;
constexpr u32 E_OUTOFMEMORY_ = 0x8007000Eu;
constexpr u32 REGDB_E_CLASSNOTREG_ = 0x80040154u;

// "ext activate GetClassID -> 00000000 {678da95c-1170-4dc9-a11f-35010586f2e5}".
constexpr MfGuid kClassId = mf_guid(0x678da95c, 0x1170, 0x4dc9, 0xa1, 0x1f, 0x35, 0x01, 0x05, 0x86, 0xf2, 0xe5);
// "attrs {de106d30-42fb-4767-808d-0fcc6811b0b9} -> 00000000 str len=25": the class id.
constexpr MfGuid kClassIdKey = mf_guid(0xde106d30, 0x42fb, 0x4767, 0x80, 0x8d, 0x0f, 0xcc, 0x68, 0x11, 0xb0, 0xb9);
// windows.foundation.collections.h IPropertySet ("config qi={8a43ed9f-...}").
constexpr MfGuid kIidIPropertySet = mf_guid(0x8a43ed9f, 0xf4e6, 0x4421, 0xac, 0xf9, 0x1d, 0xab, 0x29, 0x86, 0x82, 0x0c);
// windows.media.h IMediaExtension: IInspectable's six slots, then SetProperties.
constexpr MfGuid kIidIMediaExtension = mf_guid(0x07915118, 0x45df, 0x442b, 0x8a, 0x3f, 0xf7, 0x82, 0x6a, 0x63, 0x70, 0xab);
constexpr u32 kSetProperties = 6;
constexpr u32 kStreamRead = 3, kStreamWrite = 4;  // ISequentialStream

/// ISequentialStream::Read / Write of @p bytes through task memory.
u32 stream_io(MfRuntime& rt, Marshaler& m, GuestAddr stm, u32 slot, std::vector<u8>& bytes, u32 n, u32& done) {
    done = 0;
    const GuestAddr buf = rt.task_alloc(u64{n} + 4);
    if (buf == 0) return E_OUTOFMEMORY_;
    (void)m.write_u32(buf + n, 0);
    if (slot == kStreamWrite && n != 0 && m.memory().write_bytes(buf, bytes.data(), n).is_err()) {
        rt.task_free(buf);
        return E_POINTER_;
    }
    const u64 args[4] = {stm, buf, n, buf + n};
    const u32 hr = rt.call(m, stm, slot, args, 4);
    done = std::min(m.read_u32(buf + n).value_or(0), n);
    if (slot == kStreamRead) {
        bytes.assign(done, 0);
        if (done != 0) (void)m.memory().read_bytes(buf, bytes.data(), done);
    }
    rt.task_free(buf);
    return hr;
}

class MfExtensionActivateObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::ExtensionActivate;
    MfExtensionActivateObject(MfRuntime& rt, GuestAddr property_set) : MfAttributeObject(rt), m_props(property_set) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        // "QI IMFActivate / IMFAttributes / IPersistStream -> 00000000",
        // "QI IMarshal / IMFTransform / IInspectable -> 80004002".
        if (iid == MfObjectTable::iid(MfIface::Activate) || iid == MfObjectTable::iid(MfIface::Attributes))
            return MfIface::Activate;
        if (iid == MfObjectTable::iid(MfIface::PersistStream)) return MfIface::PersistStream;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        if (iface == MfIface::PersistStream) return persist(slot, m);
        if (slot < 33) return attrs.dispatch(slot, m);
        switch (slot) {
            case 33: return activate(m, m.arg_ptr(1), m.arg_ptr(2));
            case 34:    // ShutdownObject
            case 35: {  // DetachObject: "-> 00000000"
                GuestAddr held = 0;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    held = m_object;
                    m_object = 0;
                }
                if (held) (void)m_rt.release(m, held);
                return S_OK_;
            }
            default: return E_NOTIMPL_;
        }
    }
    void on_final_release(Marshaler& m) override {
        for (GuestAddr* p : {&m_object, &m_props}) {
            if (*p) (void)m_rt.release(m, *p);
            *p = 0;
        }
        attrs.clear(m);
    }

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::Activate; }

private:
    u32 activate(Marshaler& m, GuestAddr riid, GuestAddr out) {
        if (out == 0) return E_POINTER_;
        (void)m.write_ptr(out, 0);
        GuestAddr obj = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            obj = m_object;
        }
        if (obj == 0) {
            auto cls = attrs.get(kClassIdKey);
            const std::u16string id = cls ? cls->str : std::u16string{};
            if (!m_rt.services.ro_activate_instance) return REGDB_E_CLASSNOTREG_;  // no Windows Runtime here
            const GuestAddr slot = m_rt.task_alloc(16);
            if (slot == 0) return E_OUTOFMEMORY_;
            (void)m.write_ptr(slot, 0);
            const u32 hr = m_rt.services.ro_activate_instance(m, id, slot);  // "unknown class -> 80040154"
            obj = static_cast<GuestAddr>(m.read_ptr(slot).value_or(0));
            if ((hr & 0x80000000u) != 0 || obj == 0) {
                m_rt.task_free(slot);
                if (obj) (void)m_rt.release(m, obj);
                return (hr & 0x80000000u) != 0 ? hr : REGDB_E_CLASSNOTREG_;
            }
            if (m_props != 0) {
                // Learn IMediaExtension::SetProperties: the configuration the
                // activate was created with.
                (void)MfAttributeStore::write_guid(m, slot, kIidIMediaExtension);
                const GuestAddr q = m_rt.task_alloc(8);
                if (q != 0) {
                    (void)m.write_ptr(q, 0);
                    if (m_rt.query(m, obj, slot, q) == S_OK_) {
                        const GuestAddr ext = static_cast<GuestAddr>(m.read_ptr(q).value_or(0));
                        const u64 a[2] = {ext, m_props};
                        (void)m_rt.call(m, ext, kSetProperties, a, 2);
                        (void)m_rt.release(m, ext);
                    }
                    m_rt.task_free(q);
                }
            }
            m_rt.task_free(slot);
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_object == 0) {
                m_object = obj;
            } else {
                (void)m_rt.release(m, obj);
                obj = m_object;
            }
        }
        return m_rt.query(m, obj, riid, out);
    }

    u32 persist(u32 slot, Marshaler& m) {
        switch (slot) {
            case 3: {  // GetClassID(CLSID*)
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_;
                return MfAttributeStore::write_guid(m, p, kClassId) ? S_OK_ : E_POINTER_;
            }
            case 4: return S_FALSE_;  // IsDirty: "-> 00000001", also after Save(TRUE)
            case 5: {                 // Load(IStream*)
                const GuestAddr stm = m.arg_ptr(1);
                if (stm == 0) return E_POINTER_;
                std::vector<u8> head, blob;
                u32 got = 0;
                u32 hr = stream_io(m_rt, m, stm, kStreamRead, head, 4, got);
                if ((hr & 0x80000000u) != 0) return hr;
                if (got < 4) return E_INVALIDARG_;  // "Load from an empty stream -> 80070057"
                u32 size = 0;
                std::memcpy(&size, head.data(), 4);
                hr = stream_io(m_rt, m, stm, kStreamRead, blob, size, got);
                if ((hr & 0x80000000u) != 0) return hr;
                if (got < size || !MfAttributeStore::parse_blob(blob)) return E_INVALIDARG_;
                return attrs.from_blob_bytes(m, blob);  // "after Load: count=3 ... class string"
            }
            case 6: {  // Save(IStream*, BOOL fClearDirty)
                const GuestAddr stm = m.arg_ptr(1);
                if (stm == 0) return E_POINTER_;
                const std::vector<u8> blob = attrs.to_blob_bytes();
                std::vector<u8> out(4);
                const u32 size = static_cast<u32>(blob.size());
                std::memcpy(out.data(), &size, 4);
                out.insert(out.end(), blob.begin(), blob.end());
                // "ext activate saved bytes=172": the 156-byte attribute blob
                // follows its size, then 12 zero bytes (recorded with no
                // IUnknown item and no configuration; what Windows writes
                // there otherwise is unrecorded).
                out.insert(out.end(), 12, 0);
                u32 done = 0;
                const u32 hr = stream_io(m_rt, m, stm, kStreamWrite, out, static_cast<u32>(out.size()), done);
                return (hr & 0x80000000u) != 0 ? hr : S_OK_;
            }
            case 7: {  // GetSizeMax(ULARGE_INTEGER*): "-> 00000000 0"
                const GuestAddr p = m.arg_ptr(1);
                if (p == 0) return E_POINTER_;
                return m.write_u64(p, 0).is_ok() ? S_OK_ : E_POINTER_;
            }
            default: return E_NOTIMPL_;
        }
    }

    std::mutex m_mutex;
    GuestAddr m_object{0};  // the activated extension, one reference
    GuestAddr m_props{0};   // the configuration's IPropertySet, one reference
};

}  // namespace

u32 mf_create_media_extension_activate(MfPlatManager& mgr, Marshaler& m, GuestAddr class_id, GuestAddr configuration,
                                       GuestAddr riid, GuestAddr out) {
    MfRuntime& rt = mgr.runtime();
    if (out != 0) (void)m.write_ptr(out, 0);
    if (class_id == 0 || out == 0) return E_INVALIDARG_;  // "MFCreateMediaExtensionActivate(NULL) -> 80070057"
    std::u16string id;
    for (u32 i = 0; i < 4096; ++i) {
        const u16 c = m.memory().read_u16(class_id + i * 2).value_or(0);
        if (c == 0) break;
        id.push_back(static_cast<char16_t>(c));
    }
    GuestAddr props = 0;
    if (configuration != 0) {
        const GuestAddr sc = rt.task_alloc(24);
        if (sc == 0) return E_OUTOFMEMORY_;
        (void)MfAttributeStore::write_guid(m, sc, kIidIPropertySet);
        (void)m.write_ptr(sc + 16, 0);
        if (rt.query(m, configuration, sc, sc + 16) == S_OK_) props = static_cast<GuestAddr>(m.read_ptr(sc + 16).value_or(0));
        rt.task_free(sc);
    }
    auto obj = std::make_shared<MfExtensionActivateObject>(rt, props);
    obj->attrs.set_u32(m, mft::MFT_PROCESS_LOCAL_Attribute, 1);
    MfAttributeStore::Item cls;
    cls.key = kClassIdKey;
    cls.vt = kVtLpwstr;
    cls.str = id;
    obj->attrs.set(m, std::move(cls));
    const GuestAddr cell = rt.table.create(m, obj, MfIface::Activate);
    if (cell == 0) return E_OUTOFMEMORY_;
    const u32 hr = rt.query(m, cell, riid, out);  // "(..., IMFTransform) -> 80004002 out=null"
    (void)rt.release(m, cell);
    return hr;
}

}  // namespace vitreo::winapi::mfplat

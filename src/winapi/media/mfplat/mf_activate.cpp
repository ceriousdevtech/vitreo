// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/mfplat/mf_activate.hpp"

#include "winapi/media/mfplat/mf_transform_guids.hpp"

namespace vitreo::winapi::inline mfplat {

using namespace mft;

namespace {

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 REGDB_E_CLASSNOTREG_HR = 0x80040154u;
constexpr u32 MF_E_ATTRIBUTENOTFOUND_HR = 0xC00D36E6u;
constexpr u32 MF_E_INVALIDTYPE_HR = 0xC00D36BDu;
constexpr u32 MF_E_INVALIDREQUEST_HR = 0xC00D36B2u;

bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

/// Guest task memory holding one IID and one pointer slot, for calls that
/// take REFIID + void** (CreateInstance, QueryInterface).
class IidSlot {
public:
    IidSlot(MfRuntime& rt, Marshaler& m, const MfGuid& iid) : m_rt(rt) {
        m_at = rt.task_alloc(24);
        if (m_at != 0 && (!MfAttributeStore::write_guid(m, m_at, iid) || m.write_ptr(m_at + 16, 0).is_err())) {
            rt.task_free(m_at);
            m_at = 0;
        }
    }
    ~IidSlot() { m_rt.task_free(m_at); }
    IidSlot(const IidSlot&) = delete;
    IidSlot& operator=(const IidSlot&) = delete;
    [[nodiscard]] bool ok() const { return m_at != 0; }
    [[nodiscard]] GuestAddr iid() const { return m_at; }
    [[nodiscard]] GuestAddr out() const { return m_at + 16; }
    [[nodiscard]] GuestAddr value(Marshaler& m) const {
        auto p = m.read_ptr(m_at + 16);
        return p.is_ok() ? static_cast<GuestAddr>(p.value()) : 0;
    }

private:
    MfRuntime& m_rt;
    GuestAddr m_at{0};
};

/// Runs a host factory or CoCreateInstance for IID_IUnknown.
GuestAddr create_unknown(MfRuntime& rt, Marshaler& m, const MfTransformRegistry::HostFactory* host,
                         const MfGuid* clsid, u32& hr) {
    IidSlot slot(rt, m, kIID_IUnknown);
    if (!slot.ok()) { hr = E_OUTOFMEMORY_HR; return 0; }
    if (host != nullptr) {
        hr = (*host)(m, kIID_IUnknown, slot.out());
    } else if (clsid != nullptr && rt.services.co_create_instance) {
        hr = rt.services.co_create_instance(m, *clsid, kIID_IUnknown, slot.out());
    } else {
        hr = REGDB_E_CLASSNOTREG_HR;
        return 0;
    }
    const GuestAddr obj = slot.value(m);
    if (failed(hr)) {
        if (obj != 0) (void)rt.release(m, obj);
        return 0;
    }
    if (obj == 0) hr = E_POINTER_HR;
    return obj;
}

} // namespace

MfActivateObject::MfActivateObject(MfRuntime& rt, MfTransformRegistry& reg, Kind kind, MftRegistration reg_copy)
    : MfAttributeObject(rt), m_transforms(reg), m_kind(kind), m_reg(std::move(reg_copy)) {}

std::optional<MfIface> MfActivateObject::query(const MfGuid& iid) const {
    if (iid == IID_IMFActivate || iid == MfObjectTable::iid(MfIface::Attributes)) return MfIface::Activate;
    return std::nullopt;
}

u64 MfActivateObject::call(MfIface iface, u32 slot, Marshaler& m) {
    (void)iface;
    switch (slot) {
        case 33: return activate_object(m, m.arg_ptr(1), m.arg_ptr(2));
        case 34: return shutdown_object(m);
        case 35: return detach_object(m);
        default: return slot < 33 ? attrs.dispatch(slot, m) : E_NOTIMPL_HR;
    }
}

GuestAddr MfActivateObject::held_object() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_object;
}

GuestAddr MfActivateObject::create(Marshaler& m, u32& hr) {
    hr = S_OK_HR;
    GuestAddr obj = 0;
    switch (m_kind) {
        case Kind::ClassFactory: {
            IidSlot slot(m_rt, m, kIID_IUnknown);
            if (!slot.ok()) { hr = E_OUTOFMEMORY_HR; return 0; }
            const u64 args[4] = {m_reg.class_factory, 0, slot.iid(), slot.out()};
            hr = m_rt.call(m, m_reg.class_factory, 3, args, 4);  // IClassFactory::CreateInstance
            obj = slot.value(m);
            if (failed(hr)) {
                if (obj != 0) (void)m_rt.release(m, obj);
                return 0;
            }
            if (obj == 0) { hr = E_POINTER_HR; return 0; }
            return obj;  // local registrations are never unlocked (recorded)
        }
        case Kind::Packaged: {
            auto host = m_transforms.packaged_host(m_reg.name);
            if (!host) { hr = REGDB_E_CLASSNOTREG_HR; return 0; }
            obj = create_unknown(m_rt, m, &*host, nullptr, hr);
            break;
        }
        case Kind::ComClsid:
        case Kind::TransformActivate: {
            auto item = attrs.get(MFT_TRANSFORM_CLSID_Attribute);
            if (!item) { hr = MF_E_ATTRIBUTENOTFOUND_HR; return 0; }
            if (item->vt != kVtClsid) { hr = MF_E_INVALIDTYPE_HR; return 0; }
            const MfGuid clsid = item->guid;
            auto host = m_transforms.host_class(clsid);
            obj = create_unknown(m_rt, m, host ? &*host : nullptr, &clsid, hr);
            if (obj == 0) return 0;
            if (!attrs.get_guid(MF_TRANSFORM_CATEGORY_Attribute)) {
                (void)m_rt.release(m, obj);
                hr = MF_E_ATTRIBUTENOTFOUND_HR;
                return 0;
            }
            break;
        }
    }
    if (obj == 0) return 0;
    // Learn "Field of Use Restrictions": the activate hands the new object to
    // the application's IMFFieldOfUseMFTUnlock::Unlock. Local registrations
    // are never unlocked (recorded "fieldofuse fresh unlock ... Unlock calls=0").
    const bool fou = (attrs.get_u32(MF_TRANSFORM_FLAGS_Attribute).value_or(0) & kMftEnumFieldOfUse) != 0;
    auto unlock = attrs.get(MFT_FIELDOFUSE_UNLOCK_Attribute);
    if (fou && m_reg.source != MftSource::Local && unlock && unlock->vt == kVtUnknown && unlock->punk != 0) {
        IidSlot slot(m_rt, m, IID_IMFFieldOfUseMFTUnlock);
        if (!slot.ok()) {
            (void)m_rt.release(m, obj);
            hr = E_OUTOFMEMORY_HR;
            return 0;
        }
        hr = m_rt.query(m, unlock->punk, slot.iid(), slot.out());
        const GuestAddr u = slot.value(m);
        if (!failed(hr) && u != 0) {
            const u64 args[2] = {u, obj};
            hr = m_rt.call(m, u, 3, args, 2);  // IMFFieldOfUseMFTUnlock::Unlock(IUnknown*)
            (void)m_rt.release(m, u);
        }
        if (failed(hr)) {
            (void)m_rt.release(m, obj);
            return 0;
        }
        hr = S_OK_HR;
    }
    return obj;
}

u32 MfActivateObject::activate_object(Marshaler& m, GuestAddr riid, GuestAddr out) {
    GuestAddr obj = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_failed) {
            if (out != 0) (void)m.write_ptr(out, 0);
            return MF_E_INVALIDREQUEST_HR;  // recorded "... null-out ActivateObject -> c00d36b2"
        }
        obj = m_object;
    }
    if (obj == 0) {
        // Created with no lock held: the guest's CreateInstance may call
        // back into enumeration or registration.
        u32 hr = S_OK_HR;
        GuestAddr made = create(m, hr);
        if (made == 0) {
            if (m_kind == Kind::ClassFactory) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_failed = true;
            }
            if (out != 0) (void)m.write_ptr(out, 0);
            return hr;
        }
        GuestAddr extra = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_object == 0) m_object = made;
            else extra = made;  // another thread won the race
            obj = m_object;
        }
        if (extra != 0) (void)m_rt.release(m, extra);
    }
    // Recorded "local ActivateObject NULL out -> 80004003 CreateInstance calls=1".
    if (out == 0 || riid == 0) return E_POINTER_HR;
    return m_rt.query(m, obj, riid, out);
}

u32 MfActivateObject::shutdown_object(Marshaler& m) {
    // Recorded "local factory-a ShutdownObject -> 80004001 IMFShutdown QI calls=0".
    if (m_kind == Kind::ClassFactory) return E_NOTIMPL_HR;
    GuestAddr obj = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        obj = m_object;
        m_object = 0;
    }
    if (obj == 0) return S_OK_HR;  // recorded "ShutdownObject (nothing held) -> 00000000"
    IidSlot slot(m_rt, m, IID_IMFShutdown);
    if (slot.ok() && !failed(m_rt.query(m, obj, slot.iid(), slot.out()))) {
        const GuestAddr sd = slot.value(m);
        if (sd != 0) {
            const u64 args[1] = {sd};
            (void)m_rt.call(m, sd, 3, args, 1);  // IMFShutdown::Shutdown
            (void)m_rt.release(m, sd);
        }
    }
    (void)m_rt.release(m, obj);
    return S_OK_HR;
}

u32 MfActivateObject::detach_object(Marshaler& m) {
    // Recorded "H264 DetachObject -> 80004001", "local factory-a DetachObject ->
    // 80004001", "transform activate DetachObject empty -> 80004001", and
    // "HEVC DetachObject -> 00000000" / "... after DetachObject -> other".
    if (m_kind != Kind::Packaged) return E_NOTIMPL_HR;
    GuestAddr obj = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        obj = m_object;
        m_object = 0;
    }
    if (obj != 0) (void)m_rt.release(m, obj);
    return S_OK_HR;
}

void MfActivateObject::on_final_release(Marshaler& m) {
    GuestAddr obj = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        obj = m_object;
        m_object = 0;
    }
    if (obj != 0) (void)m_rt.release(m, obj);
    if (m_kind == Kind::ClassFactory && m_reg.class_factory != 0) (void)m_rt.release(m, m_reg.class_factory);
    MfAttributeObject::on_final_release(m);
}

GuestAddr mf_new_transform_activate(Marshaler& m, MfRuntime& rt, MfTransformRegistry& reg, const MftRegistration& r,
                                    bool adopt_factory_ref) {
    using Kind = MfActivateObject::Kind;
    const Kind kind = r.source == MftSource::Packaged                        ? Kind::Packaged
                      : (r.source == MftSource::Local && r.class_factory != 0) ? Kind::ClassFactory
                                                                             : Kind::ComClsid;
    auto obj = std::make_shared<MfActivateObject>(rt, reg, kind, r);
    auto& st = obj->attrs;
    const bool local = r.source == MftSource::Local;
    // Recorded attribute lists ("local factory-a attrs count -> 00000000 3",
    // "match local by-clsid probe-a attrs count -> 00000000 4", "video
    // MFVideoFormat_H264 act 0 attrs count -> 00000000 6"): a local activate
    // carries no name and no type lists.
    if (!local) {
        MfAttributeStore::Item name;
        name.key = MFT_FRIENDLY_NAME_Attribute;
        name.vt = kVtLpwstr;
        name.str = r.name;
        st.set(m, std::move(name));
        if (!r.inputs.empty()) st.set_blob(m, MFT_INPUT_TYPES_Attributes, mft_types_to_blob(r.inputs));
    }
    if (local) st.set_u32(m, MFT_PROCESS_LOCAL_Attribute, 1);
    if (r.clsid) st.set_guid(m, MFT_TRANSFORM_CLSID_Attribute, *r.clsid);
    if (!local && !r.outputs.empty()) st.set_blob(m, MFT_OUTPUT_TYPES_Attributes, mft_types_to_blob(r.outputs));
    st.set_u32(m, MF_TRANSFORM_FLAGS_Attribute, mft_reported_flags(r.flags));
    st.set_guid(m, MF_TRANSFORM_CATEGORY_Attribute, r.category);
    if (!r.attributes_blob.empty()) {
        if (auto items = MfAttributeStore::parse_blob(r.attributes_blob)) {
            for (auto& it : *items) st.set(m, std::move(it));
        }
    }
    if (kind == Kind::ClassFactory && !adopt_factory_ref) rt.add_ref(m, r.class_factory);
    const GuestAddr cell = rt.table.create(m, obj, MfIface::Activate);
    if (cell == 0 && kind == Kind::ClassFactory) (void)rt.release(m, r.class_factory);
    return cell;
}

u32 mf_create_transform_activate(Marshaler& m, MfRuntime& rt, MfTransformRegistry& reg, GuestAddr out) {
    // Recorded "MFCreateTransformActivate(NULL) -> 80004003".
    if (out == 0) return E_POINTER_HR;
    MftRegistration empty;
    empty.source = MftSource::Persistent;
    auto obj = std::make_shared<MfActivateObject>(rt, reg, MfActivateObject::Kind::TransformActivate, empty);
    const GuestAddr cell = rt.table.create(m, obj, MfIface::Activate);
    if (cell == 0) {
        (void)m.write_ptr(out, 0);
        return E_OUTOFMEMORY_HR;
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return E_POINTER_HR;
    }
    return S_OK_HR;
}

} // namespace vitreo::winapi::mfplat

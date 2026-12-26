// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_activate.hpp
/// @brief IMFActivate for transforms: the activates MFTEnumEx / MFTEnum2
/// hand out for every registration kind, and MFCreateTransformActivate.
///
/// Contract sources: Learn IMFActivate, "Activation Objects", "Field of Use
/// Restrictions", MFCreateTransformActivate; mfobjects.h (vtable);
/// mf_video_mft_probe / mf_audio_mft_probe "<codec> identity" and
/// mf_m2_registry_probe "== Local registration", "== MFTUnregister and
/// MFCreateTransformActivate", "== Packaged HEVC", "== Activate stores" for
/// every behaviour Learn leaves open:
///   - ActivateObject twice hands out the same object; a class-factory
///     activate creates it with CreateInstance(NULL, IID_IUnknown) and QIs
///     the caller's riid ("CreateInstance calls=1 riid=IID_IUnknown").
///   - ShutdownObject: S_OK and the next activation makes a new object for
///     COM-class, transform and packaged activates; E_NOTIMPL, object kept,
///     IMFShutdown never asked, for a class-factory activate.
///   - DetachObject: E_NOTIMPL (object kept) except on a packaged activate,
///     where it is S_OK and drops the object without shutting it down.
///   - A class-factory activate whose CreateInstance failed returns that
///     failure once with *ppv NULL, and MF_E_INVALIDREQUEST from then on.
///   - A transform activate (and every COM-class activate, which is one)
///     reads MFT_TRANSFORM_CLSID_Attribute (MF_E_ATTRIBUTENOTFOUND /
///     MF_E_INVALIDTYPE), creates the class (its failure passed through), and
///     then needs MF_TRANSFORM_CATEGORY_Attribute: without it the object is
///     released and the call fails MF_E_ATTRIBUTENOTFOUND ("transform
///     activate H264 CLSID+category ActivateObject -> 00000000", "... CLSID+flags
///     -> c00d36e6", "... unregistered clsid ActivateObject -> 80040154").
///   - A local registration's IMFFieldOfUseMFTUnlock is never called
///     ("fieldofuse fresh unlock ActivateObject -> 00000000 ... Unlock
///     calls=0"); a registry or packaged FIELDOFUSE transform is unlocked as
///     Learn "Field of Use Restrictions" describes.

#pragma once

#include <vitreo/common.hpp>
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_transform_registry.hpp"

#include <mutex>

namespace vitreo::winapi::inline mfplat {

class MfActivateObject final : public MfAttributeObject {
public:
    static constexpr MfKind kKind = MfKind::Activate;
    enum class Kind : u8 { ComClsid, ClassFactory, Packaged, TransformActivate };

    MfActivateObject(MfRuntime& rt, MfTransformRegistry& reg, Kind kind, MftRegistration reg_copy);
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind || MfAttributeObject::is_kind(k); }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override;
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override;
    void on_final_release(Marshaler& m) override;

    [[nodiscard]] u32 activate_object(Marshaler& m, GuestAddr riid, GuestAddr out);
    [[nodiscard]] u32 shutdown_object(Marshaler& m);
    [[nodiscard]] u32 detach_object(Marshaler& m);

    [[nodiscard]] Kind kind() const { return m_kind; }
    [[nodiscard]] const MftRegistration& registration() const { return m_reg; }
    /// The object held between activations (0 when none).
    [[nodiscard]] GuestAddr held_object() const;

protected:
    [[nodiscard]] MfIface attribute_cell() const override { return MfIface::Activate; }

private:
    /// Creates the object as IUnknown (*@p hr the failure).
    [[nodiscard]] GuestAddr create(Marshaler& m, u32& hr);

    MfTransformRegistry& m_transforms;
    const Kind m_kind;
    const MftRegistration m_reg;
    mutable std::mutex m_mutex;
    GuestAddr m_object{0};       // guest IUnknown held, one reference
    bool m_failed{false};        // class-factory creation failed once
};

/// A new activate for @p r with its attributes set as enumeration sets them
/// (Learn "Transform Attributes"; recorded attribute lists per kind).
/// Returns the IMFActivate cell (0 when out of cells). A factory-backed local
/// activate holds a reference on its class factory: with @p adopt_factory_ref
/// it takes over one the caller already owns (a Snapshot::factory_refs entry),
/// otherwise it AddRefs. Either way that reference is released if no cell is
/// made.
[[nodiscard]] GuestAddr mf_new_transform_activate(Marshaler& m, MfRuntime& rt, MfTransformRegistry& reg,
                                                  const MftRegistration& r, bool adopt_factory_ref = false);
/// MFCreateTransformActivate(IMFActivate** ppActivate).
[[nodiscard]] u32 mf_create_transform_activate(Marshaler& m, MfRuntime& rt, MfTransformRegistry& reg, GuestAddr out);

/// The MF_TRANSFORM_FLAGS_Attribute value of a registration: its flags, 0
/// reported as MFT_ENUM_FLAG_SYNCMFT (recorded "local factory-a (Flags=0)
/// MF_TRANSFORM_FLAGS_Attribute -> 00000000 MFT_ENUM_FLAG_SYNCMFT").
[[nodiscard]] inline u32 mft_reported_flags(u32 flags) { return flags == 0 ? kMftEnumSync : flags; }

} // namespace vitreo::winapi::mfplat

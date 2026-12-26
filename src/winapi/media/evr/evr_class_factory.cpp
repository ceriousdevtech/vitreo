// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/evr/evr_class_factory.hpp"

#include "winapi/media/evr/evr_media_sink.hpp"
#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfsrc/mf_source_guids.hpp"
#include "vitreo/graphics_iids.hpp"

#include <functional>
#include <memory>

namespace vitreo::winapi::inline evr {

namespace {

namespace ms = mfsession;

constexpr u32 S_OK_HR = 0;
constexpr u32 E_NOTIMPL_HR = 0x80004001u;
constexpr u32 E_NOINTERFACE_HR = 0x80004002u;
constexpr u32 E_POINTER_HR = 0x80004003u;
constexpr u32 E_OUTOFMEMORY_HR = 0x8007000Eu;
constexpr u32 E_INVALIDARG_HR = 0x80070057u;
constexpr u32 CLASS_E_NOAGGREGATION_HR = 0x80040110u;      // winerror.h
constexpr u32 CLASS_E_CLASSNOTAVAILABLE_HR = 0x80040111u;  // winerror.h

/// IID_IDirect3DDevice9 (d3d9.h): the device every EVR plug-in class makes
/// its object for (Learn: CoCreateInstance of CLSID_MFVideoMixer9 /
/// CLSID_MFVideoPresenter9 is MFCreateVideoMixer / MFCreateVideoPresenter
/// with IID_IDirect3DDevice9).
constexpr MfGuid kIidD3D9Device = kIID_IDirect3DDevice9;

/// The tearless window presenter and the playback pipeline optimizer:
/// uuids.h classes with no public interface. Recorded on winoracle-gpu and
/// winoracle alike: CoCreateInstance(IUnknown) S_OK, "object interfaces:
/// none" of the probed EVR / MF interfaces (IMarshal included), IMFTransform /
/// IMFVideoPresenter / IMFAttributes 80004002. The object is its IUnknown
/// identity, which is all a caller can observe of it.
class EvrIdentityObject final : public MfObject {
public:
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        (void)iid;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        (void)iface; (void)slot; (void)m;
        return E_NOTIMPL_HR;  // IUnknown has no slot past 2
    }
};

/// What one class's IClassFactory::CreateInstance makes (@p outer may be 0;
/// @p out is non-null and already NULLed).
using Creator = std::function<u32(Marshaler& m, GuestAddr outer, GuestAddr riid, GuestAddr out)>;

/// IClassFactory (unknwn.h: CreateInstance 3, LockServer 4).
class EvrClassFactoryObject final : public MfObject {
public:
    static constexpr MfKind kKind = MfKind::ClassFactory;
    explicit EvrClassFactoryObject(Creator c) : m_create(std::move(c)) {}
    [[nodiscard]] bool is_kind(MfKind k) const override { return k == kKind; }
    [[nodiscard]] std::optional<MfIface> query(const MfGuid& iid) const override {
        if (iid == mfsrc::kIidIClassFactory) return MfIface::ClassFactory;
        return std::nullopt;
    }
    [[nodiscard]] u64 call(MfIface iface, u32 slot, Marshaler& m) override {
        (void)iface;
        switch (slot) {
            case 3: {
                // CreateInstance(pUnkOuter, riid, ppvObject): recorded
                // "CreateInstance(NULL out) -> 80004003".
                const GuestAddr outer = m.arg_ptr(1), riid = m.arg_ptr(2), out = m.arg_ptr(3);
                if (out == 0 || riid == 0) return E_POINTER_HR;
                (void)m.write_ptr(out, 0);
                return m_create(m, outer, riid, out);
            }
            // LockServer(fLock): recorded S_OK both ways; Vitreo's classes
            // live as long as the process, so there is no server to keep.
            case 4: return S_OK_HR;
            default: return E_NOTIMPL_HR;
        }
    }

private:
    Creator m_create;
};

bool riid_is_unknown(Marshaler& m, GuestAddr riid) {
    MfGuid g{};
    return MfAttributeStore::read_guid(m, riid, g) && g == kIID_IUnknown;
}

/// CreateInstance of the two identity-only classes: recorded aggregated
/// IMFTransform 80004002 (the IUnknown-only rule first), aggregated IUnknown
/// S_OK for the tearless presenter and 80040110 for the pipeline optimizer.
u32 create_identity(MfPlatManager& mgr, Marshaler& m, bool aggregatable, GuestAddr outer, GuestAddr riid,
                    GuestAddr out) {
    MfRuntime& rt = mgr.runtime();
    if (outer != 0) {
        if (!riid_is_unknown(m, riid)) return E_NOINTERFACE_HR;
        if (!aggregatable) return CLASS_E_NOAGGREGATION_HR;
        const GuestAddr inner = rt.table.create_aggregated(m, std::make_shared<EvrIdentityObject>(), MfIface::Unknown, outer);
        if (inner == 0) return E_OUTOFMEMORY_HR;
        if (m.write_ptr(out, inner).is_err()) {
            (void)rt.table.release(m, inner);
            return E_POINTER_HR;
        }
        return S_OK_HR;
    }
    const GuestAddr cell = rt.table.create(m, std::make_shared<EvrIdentityObject>(), MfIface::Unknown);
    if (cell == 0) return E_OUTOFMEMORY_HR;
    const u32 hr = rt.query(m, cell, riid, out);
    (void)rt.table.release(m, cell);
    return hr;
}

/// CreateInstance of the mixer / presenter classes: the evr.dll plug-in
/// factories with IID_IDirect3DDevice9.
u32 create_plugin(MfPlatManager& mgr, Marshaler& m, bool presenter, GuestAddr outer, GuestAddr riid, GuestAddr out) {
    MfRuntime& rt = mgr.runtime();
    const GuestAddr dev = rt.task_alloc(16);
    if (dev == 0 || !MfAttributeStore::write_guid(m, dev, kIidD3D9Device)) {
        rt.task_free(dev);
        return E_OUTOFMEMORY_HR;
    }
    const u32 hr = presenter ? mf_create_video_presenter(mgr, m, outer, dev, riid, out)
                             : mf_create_video_mixer(mgr, m, outer, dev, riid, out);
    rt.task_free(dev);
    return hr;
}

}  // namespace

const char* mf_evr_class_server(const MfGuid& clsid) {
    if (clsid == ms::CLSID_MFVideoMixer9 || clsid == ms::CLSID_MFVideoPresenter9 ||
        clsid == ms::CLSID_EVRTearlessWindowPresenter9 || clsid == ms::CLSID_EVRPlaybackPipelineOptimizer)
        return "evr.dll";
    return nullptr;
}

u32 mf_evr_dll_get_class_object(MfPlatManager& mgr, Marshaler& m, GuestAddr rclsid, GuestAddr riid, GuestAddr out) {
    if (out != 0) (void)m.write_ptr(out, 0);
    MfGuid clsid{};
    if (rclsid == 0 || riid == 0 || out == 0 || !MfAttributeStore::read_guid(m, rclsid, clsid)) return E_INVALIDARG_HR;
    MfPlatManager* g = &mgr;
    Creator create;
    if (clsid == ms::CLSID_MFVideoMixer9 || clsid == ms::CLSID_MFVideoPresenter9) {
        const bool presenter = clsid == ms::CLSID_MFVideoPresenter9;
        create = [g, presenter](Marshaler& wm, GuestAddr outer, GuestAddr r, GuestAddr o) {
            return create_plugin(*g, wm, presenter, outer, r, o);
        };
    } else if (clsid == ms::CLSID_EVRTearlessWindowPresenter9 || clsid == ms::CLSID_EVRPlaybackPipelineOptimizer) {
        const bool aggregatable = clsid == ms::CLSID_EVRTearlessWindowPresenter9;
        create = [g, aggregatable](Marshaler& wm, GuestAddr outer, GuestAddr r, GuestAddr o) {
            return create_identity(*g, wm, aggregatable, outer, r, o);
        };
    } else {
        return CLASS_E_CLASSNOTAVAILABLE_HR;
    }
    MfRuntime& rt = mgr.runtime();
    const GuestAddr cf = rt.table.create(m, std::make_shared<EvrClassFactoryObject>(std::move(create)), MfIface::ClassFactory);
    if (cf == 0) return E_OUTOFMEMORY_HR;
    const u32 hr = rt.query(m, cf, riid, out);
    (void)rt.table.release(m, cf);
    return hr;
}

}  // namespace vitreo::winapi::evr

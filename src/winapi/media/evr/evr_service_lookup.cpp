// SPDX-License-Identifier: LGPL-2.1-only

/// @file evr_service_lookup.cpp
/// @brief The EVR's IMFTopologyServiceLookup; contract in the header.

#include "winapi/media/evr/evr_service_lookup.hpp"

#include "winapi/media/mf/mf_session_guids.hpp"
#include "winapi/media/mfplat/mf_attribute_store.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"

namespace vitreo::winapi::inline evr {

using namespace mfsession;

namespace {

constexpr u32 kSOk = 0, kENoInterface = 0x80004002u, kEPointer = 0x80004003u, kEInvalidArg = 0x80070057u,
              kENotImpl = 0x80004001u, kUnsupportedService = 0xC00D36BAu;
constexpr u32 kLookupService = 3, kGetService = 3;

struct Tmp {
    MfRuntime& rt;
    GuestAddr at;
    Tmp(MfRuntime& r, u32 size) : rt(r), at(r.task_alloc(size)) {}
    ~Tmp() { rt.task_free(at); }
};

}  // namespace

GuestAddr EvrServiceLookup::create(MfPlatManager& mgr, Marshaler& m, std::shared_ptr<EvrServiceLookup>& out) {
    out = std::make_shared<EvrServiceLookup>(mgr.runtime());
    return mgr.table().create(m, out, MfIface::TopologyServiceLookup);
}

void EvrServiceLookup::open(Caller caller, const Objects& objects) {
    std::lock_guard<std::mutex> lock(m_mu);
    m_open = true;
    m_caller = caller;
    m_objects = objects;
}

void EvrServiceLookup::close() {
    std::lock_guard<std::mutex> lock(m_mu);
    m_open = false;
    m_objects = {};
}

std::optional<MfIface> EvrServiceLookup::query(const MfGuid& iid) const {
    if (iid == MfObjectTable::iid(MfIface::TopologyServiceLookup)) return MfIface::TopologyServiceLookup;
    return std::nullopt;
}

u64 EvrServiceLookup::call(MfIface iface, u32 slot, Marshaler& m) {
    if (iface != MfIface::TopologyServiceLookup || slot != kLookupService) return kENotImpl;
    return lookup(m);
}

u32 EvrServiceLookup::lookup(Marshaler& m) {
    // LookupService(MF_SERVICE_LOOKUP_TYPE Type, DWORD dwIndex, REFGUID
    // guidService, REFIID riid, LPVOID* ppvObjects, DWORD* pnObjects).
    // Type is ignored (Learn; recorded "LookupService(ALL,0,...) 00000000").
    const u32 index = m.arg32(2);
    const GuestAddr service = m.arg_ptr(3), riid = m.arg_ptr(4), objects = m.arg_ptr(5), count = m.arg_ptr(6);
    bool open = false;
    Caller caller = Caller::Presenter;
    Objects o;
    {
        std::lock_guard<std::mutex> lock(m_mu);
        open = m_open;
        caller = m_caller;
        o = m_objects;
    }
    if (!open) return kMF_E_NOTACCEPTING;
    if (objects == 0 || count == 0) return kEPointer;
    const u32 n = m.read_u32(count).value_or(0);
    const u32 ps = m.cpu_is_64bit() ? 8u : 4u;
    // On failure every member of the array is NULL; *pnObjects is never changed.
    auto fail = [&](u32 hr) {
        for (u32 i = 0; i < n; ++i) (void)m.write_ptr(objects + i * ps, 0);
        return hr;
    };
    if (index != 0 || n == 0) return fail(kEInvalidArg);  // "LookupService(GLOBAL,1,...) 80070057", "... 80070057 n=0"
    MfGuid svc{}, iid{};
    if (service == 0 || riid == 0 || !MfAttributeStore::read_guid(m, service, svc) ||
        !MfAttributeStore::read_guid(m, riid, iid))
        return fail(kEInvalidArg);
    // One object queried; on success the other members are NULL.
    auto answer = [&](GuestAddr from) -> u32 {
        if (from == 0) return kENoInterface;
        for (u32 i = 1; i < n; ++i) (void)m.write_ptr(objects + i * ps, 0);
        const u32 hr = m_rt.query(m, from, riid, objects);
        if (hr != kSOk) (void)m.write_ptr(objects, 0);
        return hr;
    };
    // The EVR's own render-service objects: IMediaEventSink, and the clock
    // family for the presenter only once a clock is set.
    auto evr = [&]() -> u32 {
        if (iid == IID_IMediaEventSink) return answer(o.event_sink);
        if (caller == Caller::Presenter && (iid == IID_IMFClock || iid == IID_IMFTimer || iid == IID_IMFPresentationClock))
            return answer(o.clock);
        return kENoInterface;
    };
    // The other plug-in by MFGetService first, then QueryInterface
    // (recorded "plugins mixer initialize call: QI(mixer) IID_IMFGetService,
    // GetService(MR_VIDEO_MIXER_SERVICE,IID_IMFTransform) 80004002,
    // QI(mixer) IID_IMFTransform"; for the mixer's render-service lookups
    // "trusted pair ... QI(presenter) IID_IMFGetService,
    // GetService(MR_VIDEO_RENDER_SERVICE,IID_IMediaEventSink), QI(service)
    // IID_IMediaEventSink no, QI(presenter) IID_IMediaEventSink no").
    auto plugin_service = [&](GuestAddr plugin) -> u32 {
        if (plugin == 0) return kENoInterface;
        Tmp t(m_rt, 24);
        if (!t.at || !MfAttributeStore::write_guid(m, t.at, IID_IMFGetService)) return kEPointer;
        (void)m.write_ptr(t.at + 16, 0);
        if (m_rt.query(m, plugin, t.at, t.at + 16) == kSOk) {
            const GuestAddr gs = static_cast<GuestAddr>(m.read_ptr(t.at + 16).value_or(0));
            (void)m.write_ptr(objects, 0);
            const u64 args[4] = {gs, service, riid, objects};
            const u32 hr = gs ? m_rt.call(m, gs, kGetService, args, 4) : kENoInterface;
            (void)m_rt.release(m, gs);
            if (hr == kSOk && m.read_ptr(objects).value_or(0) != 0) {
                for (u32 i = 1; i < n; ++i) (void)m.write_ptr(objects + i * ps, 0);
                return kSOk;
            }
            (void)m.write_ptr(objects, 0);
        }
        return answer(plugin);
    };
    u32 hr = kUnsupportedService;
    if (svc == MR_VIDEO_RENDER_SERVICE) {
        hr = kENoInterface;
        // The mixer's render-service lookups ask the presenter first, then
        // the EVR answers (recorded "trusted pair": IMediaEventSink,
        // IMFVideoPresenter ("QI(service) IID_IMFVideoPresenter", no further
        // QI), IMFClock, each 1:1 with a probe mixer's LookupService); the
        // presenter's are the EVR's own.
        if (caller == Caller::Mixer) hr = plugin_service(o.presenter);
        if (hr != kSOk) hr = evr();
    } else if (svc == MR_VIDEO_MIXER_SERVICE && caller == Caller::Presenter) {
        hr = plugin_service(o.mixer);
    }
    return hr == kSOk ? hr : fail(hr);
}

}  // namespace vitreo::winapi::evr

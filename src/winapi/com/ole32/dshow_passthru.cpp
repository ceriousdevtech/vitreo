// SPDX-License-Identifier: LGPL-2.1-only
/// @file dshow_passthru.cpp
/// @brief CLSID_SeekingPassThru (quartz CPosPassThru): what the DirectShow
/// base classes' CreatePosPassThru builds for every transform output pin,
/// forwarding IMediaSeeking / IMediaPosition to the filter's upstream peer.
///
/// Measured on Windows 11 (tools/oracle_probe/seeking_passthru_probe.cpp,
/// tests/oracle_data/seeking_passthru_probe{32,64}.expected, x86 = x64):
/// - before Init only ISeekingPassThru answers; after it IMediaSeeking and
///   IMediaPosition too (not IDispatch, not IMediaFilter);
/// - Init: a NULL pin or an output pin is E_POINTER, a second Init E_FAIL;
/// - with the pin unconnected every forwarded method is E_NOTIMPL and its
///   outputs are left alone;
/// - aggregation: only IID_IUnknown (E_NOINTERFACE, *ppv NULL otherwise).
/// Learn ISeekingPassThru::Init: bSupportRendering TRUE makes it a renderer's
/// pass-through; renderers in other processes cannot register media times
/// with it, so both forms forward to the upstream pin.

#include "winapi/com/ole32/dshow_objects.hpp"

#include <atomic>
#include <cstdio>

namespace vitreo::winapi::dshow {

namespace {

constexpr u32 PINDIR_OUTPUT = 1;

class SeekingPassThru final : public HostObject {
public:
    std::mutex mutex;
    bool initialized{false};
    bool rendering{false};
    GuestAddr pin{0};  ///< not AddRef'd: the owning filter's input pin

    bool interface_for(const Guid& iid, Iface& out) const override {
        if (guid_eq(iid, sdk::IID_ISeekingPassThru)) { out = Iface::SeekingPassThru; return true; }
        if (!initialized) return false;
        if (guid_eq(iid, sdk::IID_IMediaSeeking)) { out = Iface::MediaSeeking; return true; }
        if (guid_eq(iid, sdk::IID_IMediaPosition)) { out = Iface::MediaPosition; return true; }
        return false;
    }

    u32 call(Marshaler& m, Iface iface, u32 slot, std::span<const u64> args) override {
        if (iface == Iface::SeekingPassThru) {
            if (slot != 3) return hr::E_NOTIMPL;
            // Init(BOOL bSupportRendering, IPin* pPin)
            const GuestAddr p = static_cast<GuestAddr>(args.size() > 1 ? args[1] : 0);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (initialized) return hr::E_FAIL;
            }
            if (p == 0) return hr::E_POINTER;
            const GuestAddr dir = host->scratch(8);
            (void)m.write_u32(dir, PINDIR_OUTPUT);
            const u32 q = host->call(m, p, Iface::Pin, 9, {dir});  // QueryDirection
            const u32 d = m.memory().read_u32(dir).value_or(PINDIR_OUTPUT);
            host->free_scratch(dir);
            if (q != hr::S_OK || d == PINDIR_OUTPUT) return hr::E_POINTER;
            std::lock_guard<std::mutex> lock(mutex);
            initialized = true;
            rendering = (args.empty() ? 0 : static_cast<u32>(args[0])) != 0;
            pin = p;
            return hr::S_OK;
        }
        if (iface != Iface::MediaSeeking && iface != Iface::MediaPosition) return hr::E_NOTIMPL;
        GuestAddr p = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            p = pin;
        }
        if (iface == Iface::MediaPosition && slot >= 3 && slot <= 6) {
            // IDispatch: no type information is published (Windows: 1).
            if (slot == 3) {
                const GuestAddr out = static_cast<GuestAddr>(args.empty() ? 0 : args[0]);
                if (out == 0) return hr::E_POINTER;
                (void)m.write_u32(out, 0);
                return hr::S_OK;
            }
            return hr::E_NOTIMPL;
        }
        // CPosPassThru::GetPeer: the pin's connected (upstream) pin.
        const GuestAddr slot_out = host->scratch(8);
        (void)m.write_ptr(slot_out, 0);
        const u32 connected = host->call(m, p, Iface::Pin, 6, {slot_out});
        const GuestAddr peer = connected == hr::S_OK ? static_cast<GuestAddr>(m.read_ptr(slot_out).value_or(0)) : 0;
        host->free_scratch(slot_out);
        if (peer == 0) return hr::E_NOTIMPL;  // measured
        const GuestAddr target =
            host->query(m, peer, iface == Iface::MediaSeeking ? sdk::IID_IMediaSeeking : sdk::IID_IMediaPosition);
        (void)host->release(m, peer);
        if (target == 0) return hr::E_NOTIMPL;
        const u32 result = host->call(m, target, iface, slot, args);
        (void)host->release(m, target);
        return result;
    }
};

}  // namespace

GuestAddr create_seeking_passthru(DShowHost& host, Marshaler& m, GuestAddr outer) {
    auto object = std::make_shared<SeekingPassThru>();
    object->outer = outer;
    // The IUnknown is its own pointer (census: ISeekingPassThru id=B).
    if (!host.publish(m, object, {Iface::InnerUnknown, Iface::SeekingPassThru, Iface::MediaSeeking,
                                  Iface::MediaPosition})) {
        return 0;
    }
    object->inner = object->pointer(Iface::InnerUnknown);
    return outer != 0 ? object->inner : object->pointer(Iface::SeekingPassThru);
}

}  // namespace vitreo::winapi::dshow

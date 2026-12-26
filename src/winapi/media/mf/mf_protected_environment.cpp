// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_protected_environment.cpp
/// @brief mf.dll MFRequireProtectedEnvironment: does any stream descriptor carry MF_SD_PROTECTED.

#include "winapi/media/mf/mf_protected_environment.hpp"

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
constexpr u32 kSFalse = 1;
constexpr u32 kEOutOfMemory = 0x8007000Eu;

[[nodiscard]] bool failed(u32 hr) { return (hr & 0x80000000u) != 0; }

// IMFPresentationDescriptor GetStreamDescriptorCount 33 /
// GetStreamDescriptorByIndex 34 (after IMFAttributes' 30); IMFAttributes
// GetUINT32 7 (mfidl.h, mfobjects.h).
constexpr u32 kPdCount = 33, kPdByIndex = 34, kGetUint32 = 7;

}  // namespace

u32 mf_require_protected_environment(MfPlatManager& mgr, Marshaler& m, GuestAddr pd) {
    if (pd == 0) {
        // Recorded "MFRequireProtectedEnvironment(NULL): exception c0000005".
        (void)m.raise_access_violation(false, 0);
        return kSOk;
    }
    MfRuntime& rt = mgr.runtime();
    const GuestAddr sc = rt.task_alloc(48);
    if (sc == 0) return kEOutOfMemory;
    (void)m.write_u32(sc, 0);
    u64 a[4] = {pd, sc, 0, 0};
    u32 hr = rt.call(m, pd, kPdCount, a, 2);
    const u32 count = failed(hr) ? 0 : m.read_u32(sc).value_or(0);
    bool any = false;
    for (u32 i = 0; i < count && !any; ++i) {
        (void)m.write_ptr(sc + 8, 0);
        a[0] = pd; a[1] = i; a[2] = sc; a[3] = sc + 8;
        if (failed(rt.call(m, pd, kPdByIndex, a, 4))) continue;
        const GuestAddr sd = static_cast<GuestAddr>(m.read_ptr(sc + 8).value_or(0));
        if (sd == 0) continue;
        // Learn: "checks whether any of the stream descriptors ... have the
        // MF_SD_PROTECTED attribute with the value TRUE": selected or not
        // ("stream 1 protected deselected -> 00000000"), any non-zero UINT32
        // ("MF_SD_PROTECTED 2 -> 00000000"), not a UINT64 ("as UINT64 1 ->
        // 00000001": GetUINT32's MF_E_INVALIDTYPE).
        (void)MfAttributeStore::write_guid(m, sc + 16, mfsession::MF_SD_PROTECTED);
        (void)m.write_u32(sc + 32, 0);
        const u64 g[3] = {sd, sc + 16, sc + 32};
        if (!failed(rt.call(m, sd, kGetUint32, g, 3)) && m.read_u32(sc + 32).value_or(0) != 0) any = true;
        (void)rt.release(m, sd);
    }
    rt.task_free(sc);
    return any ? kSOk : kSFalse;
}


}  // namespace vitreo::winapi::mf

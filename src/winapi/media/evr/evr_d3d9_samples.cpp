// SPDX-License-Identifier: LGPL-2.1-only

#include "winapi/media/evr/evr_d3d9_samples.hpp"

#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_d3d9_samples.hpp"
#include "winapi/media/mfplat/mf_samples.hpp"
#include "winapi/media/mfplat/mf_video_sample_allocator.hpp"

namespace vitreo::winapi::inline evr {

namespace {
constexpr u32 kSOk = 0;
constexpr u32 kEPointer = 0x80004003u;
constexpr u32 kEInvalidArg = 0x80070057u;
constexpr u32 kEOutOfMemory = 0x8007000Eu;
}  // namespace

u32 mf_create_video_sample_from_surface(MfPlatManager& mgr, Marshaler& m, GuestAddr surface, GuestAddr out) {
    // Recorded "MFCreateVideoSampleFromSurface(NULL, NULL) -> 80070057".
    if (out == 0) return kEInvalidArg;
    MfRuntime& rt = mgr.runtime();
    auto s = mgr.samples().create_tracked_host(m);
    if (!s) {
        (void)m.write_ptr(out, 0);
        return kEOutOfMemory;
    }
    s->enable_desired_sample();
    const GuestAddr cell = rt.table.primary_cell(*s);
    if (surface != 0) {
        GuestAddr buffer = 0;
        if (const u32 hr = mf_create_d3d9_surface_buffer_host(rt, m, surface, buffer); hr != kSOk) {
            (void)rt.table.release(m, cell);
            (void)m.write_ptr(out, 0);
            return hr;
        }
        s->add_buffer(m, buffer);
        (void)rt.table.release(m, buffer);
    }
    if (m.write_ptr(out, cell).is_err()) {
        (void)rt.table.release(m, cell);
        return kEPointer;
    }
    return kSOk;
}

u32 mf_create_evr_video_sample_allocator(MfPlatManager& mgr, Marshaler& m, GuestAddr riid, GuestAddr out) {
    return evr_create_video_sample_allocator(mgr, m, riid, out);
}

}  // namespace vitreo::winapi::evr

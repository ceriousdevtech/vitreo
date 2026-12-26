// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_swap_chain.cpp
/// @brief IDirect3DSwapChain9.
///
/// Present, GetFrontBufferData, GetBackBuffer, GetRasterStatus,
/// GetDisplayMode, GetDevice and GetPresentParameters, for the device's
/// implicit swap chain and for chains made by CreateAdditionalSwapChain.

#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "winapi/graphics/d3d9/d3d9_switches.hpp"
#include "winapi/graphics/d3d9/d3d9_frame_dump.hpp"

#include "core/memory/guest_memory.hpp"
#include <vitreo/diagnostics.hpp>
#include "winapi/core/host_gui_pump.hpp"
#include "winapi/core/marshaler.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace vitreo::winapi::inline d3d9 {

// =============================================================================
// IDirect3DSwapChain9
// =============================================================================

void D3D9Manager::dispatch_swap_chain(Marshaler& m, usize slot, u32 self) {
    if (dispatch_unknown(m, slot, self, D3D9InterfaceId::SwapChain)) return;

    ComObject* entry = find(self, D3D9InterfaceId::SwapChain);
    ComObject* owner = entry != nullptr
                           ? find(entry->device, D3D9InterfaceId::Device)
                           : nullptr;
    if (owner == nullptr || !owner->device_state) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    DeviceState& state = *owner->device_state;
    SwapChainState* additional =
        entry->swap_chain_state ? entry->swap_chain_state.get() : nullptr;

    // Implicit chain (no SwapChainState) presents through DeviceState; chains
    // from CreateAdditionalSwapChain own their backend + back buffer.
    ::vitreo::graphics::BackendSwapChain* backend =
        additional != nullptr ? additional->swap_chain.get()
                              : state.swap_chain.get();
    const u32 back_buffer = additional != nullptr
                                ? additional->back_buffer_surface
                                : state.back_buffer_surface;
    const auto& present_parameters =
        additional != nullptr ? additional->present_parameters
                              : state.present_parameters;
    switch (slot) {
    case 3: { // Present(pSourceRect, pDestRect, hDestWindowOverride,
              //         pDirtyRegion, dwFlags)
        // Same contract as IDirect3DDevice9::Present / PresentEx: refuse
        // while inside a scene, flush the active pass, then flip. Skipping
        // the flush left draws stranded in an uncommitted pass, so the
        // drawable never showed new frames after the device Present path
        // was no longer used.
        const PresentTarget target{
            backend, &present_parameters,
            additional != nullptr ? &additional->present_stats
                                  : &state.implicit_present_stats,
            additional != nullptr ? additional->presentation_host
                                  : state.presentation_host};
        m.set_return(present_chain(m, entry->device, state, target,
                                   m.arg_ptr(1), m.arg_ptr(2),
                                   static_cast<u32>(m.arg(3)), m.arg_ptr(4),
                                   static_cast<u32>(m.arg(5)),
                                   "IDirect3DSwapChain9::Present"));
        return;
    }
    case 4: // GetFrontBufferData
        // Learn: IDirect3DSwapChain9::GetFrontBufferData(pDestSurface).
        // Same helper as IDirect3DDevice9::GetFrontBufferData; this chain's
        // presentable back buffer is the readback source.
        get_front_buffer_data(m, state, backend, back_buffer,
                              static_cast<u32>(m.arg(1)));
        return;
    case 5: { // GetBackBuffer
        const u32 index = static_cast<u32>(m.arg(1));
        const u32 type = static_cast<u32>(m.arg(2));
        const GuestAddr out = m.arg_ptr(3);
        if (out != 0) (void)m.write_ptr(out, 0);
        if (index != 0 || type != D3DBACKBUFFER_TYPE_MONO || out == 0 ||
            back_buffer == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        (void)add_ref(back_buffer);
        if (m.write_ptr(out, back_buffer).is_err()) {
            (void)release(back_buffer);
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 6: // GetRasterStatus
        // Learn: IDirect3DSwapChain9::GetRasterStatus(pRasterStatus).
        get_raster_status(m, 0, m.arg_ptr(1));
        return;
    case 7: { // GetDisplayMode
        const GuestAddr out = m.arg_ptr(1);
        std::array<u32, 4> mode{};
        if (out == 0 || !current_display_mode(mode) ||
            m.memory().write_bytes(
                out, reinterpret_cast<const Byte*>(mode.data()),
                D3DDISPLAYMODE_SIZE).is_err()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 8: { // GetDevice
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        (void)add_ref(entry->device);
        if (m.write_ptr(out, entry->device).is_err()) {
            (void)release(entry->device);
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 9: { // GetPresentParameters
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0 ||
            !write_guest_present_parameters(m, out, present_parameters)) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
        return;
    }
    case 10: // GetLastPresentCount
    case 11: // GetPresentStats
    case 12: { // GetDisplayModeEx
        const PresentTarget target{
            backend, &present_parameters,
            additional != nullptr ? &additional->present_stats
                                  : &state.implicit_present_stats,
            additional != nullptr ? additional->presentation_host
                                  : state.presentation_host};
        dispatch_swap_chain_ex(m, slot, self, state, target);
        return;
    }
    default:
        m.set_return(E_NOTIMPL_D3D);
        return;
    }
}

} // namespace vitreo::winapi::d3d9

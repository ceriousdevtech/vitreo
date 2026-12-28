// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_device_present.cpp
/// @brief IDirect3DDevice9 swap chains, Reset and Present.
///
/// Vtable slots 13-18 of IDirect3DDevice9, routed here from
/// `D3D9Manager::dispatch_device` in d3d9_device_dispatch.cpp.

#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "winapi/graphics/d3d9/d3d9_switches.hpp"
#include "winapi/graphics/d3d9/d3d9_frame_dump.hpp"
#include "winapi/graphics/d3d9/d3d9_device_internal.hpp"
#include "winapi/graphics/d3d9/d3d9ex_sdk.hpp"
#include "graphics/common/present_rate.hpp"
#include "graphics/contracts/present_pacing.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/graphics/common/frame_hold.hpp"
#include <vitreo/diagnostics.hpp>

#include <algorithm>
#include <cmath>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>

namespace vitreo::winapi::inline d3d9 {

namespace {

// D3DPRESENT_INTERVAL_IMMEDIATE asks to present without waiting for vblank.
// On real hardware that is nearly free: the flip is queued and the caller
// returns. Vitreo's present is not free -- each one stages a full-screen copy
// of the back buffer and blits it to a drawable -- so an IMMEDIATE loop runs
// as fast as the GPU can absorb those copies and blocks the guest thread on
// backpressure for the difference.
//
// Measured: 168,523 presents in 195s (~850/s) costing 90s,
// which was 62% of all Vitreo work and ~46% of the render thread's wall. On a
// 60Hz display roughly fourteen of every fifteen of those frames are never
// shown, so the work is invisible by construction, and the core it burns is
// one the loader needs.
//
// Honouring IMMEDIATE as INTERVAL_ONE trades a frame rate nobody can see for
// that core. It reuses the vsync path that already exists and is exercised by
// every INTERVAL_ONE title, rather than adding a new present-skip -- skipping
// was tried before and flickered, because it dropped Draw/Clear with the frame.
// Set VITREO_D3D9_UNTHROTTLED=1 to get the old behaviour (benchmarks, or any
// title that genuinely wants uncapped presentation).
[[nodiscard]] u32 effective_present_sync(u32 interval) noexcept {
    constexpr u32 kImmediate = 0x80000000u;
    if (interval != kImmediate) return 1u;
    const bool unthrottled = switches::d3d9::d3d9_unthrottled.enabled();
    return unthrottled ? 0u : 1u;
}

} // namespace

/// IDirect3DDevice9::CreateAdditionalSwapChain (slot 13).
void D3D9Manager::device_create_additional_swap_chain(Marshaler& m, u32 self,
                                                      DeviceState& state) {
    // Learn: windowed multi-view chains only; one fullscreen chain per
    // device (the implicit one). pPresentationParameters is in/out.
    const GuestAddr parameters_in = m.arg_ptr(1);
    const GuestAddr out = m.arg_ptr(2);
    if (out != 0) (void)m.write_ptr(out, 0);
    if (parameters_in == 0 || out == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    if (!state.ex && state.lost) {
        m.set_return(D3DERR_DEVICELOST);
        return;
    }
    if (state.present_field(PP_WINDOWED) == 0) {
        VITREO_TRACE("[d3d9] CreateAdditionalSwapChain -> INVALIDCALL "
                     "(device is exclusive fullscreen)\n");
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    if (m_backend == nullptr || !m_backend->available()) {
        m.set_return(D3DERR_NOTAVAILABLE);
        return;
    }

    std::array<u8, D3DPRESENT_PARAMETERS_SIZE> parameters{};
    if (!read_guest_present_parameters(m, parameters_in, parameters)) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    const auto read_pp = [&](usize offset) -> u32 {
        u32 value = 0;
        std::memcpy(&value, parameters.data() + offset, sizeof(value));
        return value;
    };
    const auto write_pp = [&](usize offset, u32 value) {
        std::memcpy(parameters.data() + offset, &value, sizeof(value));
    };

    if (read_pp(PP_WINDOWED) == 0) {
        // Learn: any given device can support only one full-screen chain.
        VITREO_TRACE("[d3d9] CreateAdditionalSwapChain -> INVALIDCALL "
                     "(additional chain must be windowed)\n");
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    if (state.ex) {
        const u32 ex_check =
            validate_present_parameters(parameters, false, 0, m);
        if (ex_check != D3D_OK) {
            m.set_return(ex_check);
            return;
        }
    }

    u32 width = read_pp(PP_BACK_BUFFER_WIDTH);
    u32 height = read_pp(PP_BACK_BUFFER_HEIGHT);
    u32 format = read_pp(PP_BACK_BUFFER_FORMAT);
    u32 window = read_pp(PP_DEVICE_WINDOW);
    if (window == 0) window = state.focus_window;
    resolve_present_back_buffer(true, window, width, height, format);
    if (width == 0 || height == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    const ::vitreo::graphics::PixelFormat backend_format =
        d3d9_backend_format(format);
    if (backend_format == ::vitreo::graphics::PixelFormat::Unknown) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }

    if (window == 0 || !m_presentation_view_resolver) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    u32 presentation_host = window;
    void* native_view = presentation_view_for(window, presentation_host);
    if (native_view == nullptr) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }

    u32 buffer_count = read_pp(PP_BACK_BUFFER_COUNT);
    if (buffer_count == 0) buffer_count = 1;
    write_pp(PP_BACK_BUFFER_WIDTH, width);
    write_pp(PP_BACK_BUFFER_HEIGHT, height);
    write_pp(PP_BACK_BUFFER_FORMAT, format);
    write_pp(PP_BACK_BUFFER_COUNT, buffer_count);
    write_pp(PP_DEVICE_WINDOW, window);

    ::vitreo::graphics::BackendSwapChainDesc desc{};
    desc.native_view = native_view;
    desc.width = width;
    desc.height = height;
    desc.pixel_format = backend_format;
    desc.buffer_count = std::clamp(buffer_count + 1u, 2u, 3u);
    desc.vsync = read_pp(PP_PRESENTATION_INTERVAL) != 0x80000000u;
    desc.depth_stencil = true;
    const u32 multi_sample = read_pp(PP_MULTI_SAMPLE_TYPE);
    const u32 multi_quality = read_pp(PP_MULTI_SAMPLE_QUALITY);
    if (multi_sample != D3DMULTISAMPLE_NONE) {
        if (!d3d9_multisample_supported(m_backend, multi_sample) ||
            (read_pp(PP_FLAGS) & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) !=
                0 ||
            read_pp(PP_SWAP_EFFECT) != D3DSWAPEFFECT_DISCARD) {
            m.set_return(D3DERR_NOTAVAILABLE);
            return;
        }
        desc.sample_count = d3d9_raster_sample_count(
            multi_sample, multi_quality, m_backend);
    }

    auto backend_chain = m_backend->create_swap_chain(desc);
    if (!backend_chain || !backend_chain->valid()) {
        m.set_return(D3DERR_NOTAVAILABLE);
        return;
    }

    const u32 chain = alloc_com_object(D3D9InterfaceId::SwapChain, self);
    if (chain == 0) {
        m.set_return(E_OUTOFMEMORY_D3D);
        return;
    }
    ComObject* chain_entry = find(chain, D3D9InterfaceId::SwapChain);
    if (chain_entry == nullptr) {
        destroy_object(chain);
        m.set_return(E_OUTOFMEMORY_D3D);
        return;
    }
    chain_entry->ex = state.ex;
    auto chain_state = std::make_unique<SwapChainState>();
    chain_state->present_parameters = parameters;
    chain_state->swap_chain = std::move(backend_chain);
    chain_state->presentation_host = presentation_host;
    chain_state->back_buffer_surface = create_surface_object(
        self, width, height, format, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT,
        static_cast<int>(SurfaceState::Kind::BackBuffer), 0, 0, 0,
        multi_sample);
    if (chain_state->back_buffer_surface == 0) {
        destroy_object(chain);
        m.set_return(D3DERR_OUTOFVIDEOMEMORY);
        return;
    }
    if (ComObject* back = find(chain_state->back_buffer_surface,
                               D3D9InterfaceId::Surface);
        back != nullptr && back->surface) {
        back->surface->swap_chain_color =
            chain_state->swap_chain->color_target();
        back->surface->lockable_target =
            (read_pp(PP_FLAGS) & D3DPRESENTFLAG_LOCKABLE_BACKBUFFER) != 0;
    }
    if (read_pp(PP_ENABLE_AUTO_DEPTH_STENCIL) != 0) {
        const u32 depth_format = read_pp(PP_AUTO_DEPTH_STENCIL_FORMAT);
        chain_state->depth_stencil_surface = create_surface_object(
            self, width, height, depth_format, D3DUSAGE_DEPTHSTENCIL,
            D3DPOOL_DEFAULT,
            static_cast<int>(SurfaceState::Kind::DepthStencil), 0, 0, 0,
            multi_sample);
        if (chain_state->depth_stencil_surface == 0) {
            destroy_object(chain_state->back_buffer_surface);
            destroy_object(chain);
            m.set_return(D3DERR_OUTOFVIDEOMEMORY);
            return;
        }
    }
    chain_entry->swap_chain_state = std::move(chain_state);
    state.additional_swap_chains.push_back(chain);

    if (m.memory().write_bytes(parameters_in, parameters.data(),
                               parameters.size()).is_err() ||
        m.write_ptr(out, chain).is_err()) {
        // Roll back the published chain on a guest write failure.
        state.additional_swap_chains.pop_back();
        destroy_object(chain);
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    VITREO_TRACE("[d3d9] CreateAdditionalSwapChain -> 0x%08x %ux%u "
                 "(chains=%zu)\n",
                 chain, width, height,
                 state.additional_swap_chains.size() + 1u);
    m.set_return(D3D_OK);
}

/// IDirect3DDevice9::GetSwapChain (slot 14).
[[gnu::always_inline]]
void D3D9Manager::device_get_swap_chain(Marshaler& m, DeviceState& state) {
    // Learn: ordinals address CreateDevice implicit chains only (see
    // GetNumberOfSwapChains). Additional chains are returned from
    // CreateAdditionalSwapChain and are not GetSwapChain-enumerable.
    const u32 index = static_cast<u32>(m.arg(1));
    const GuestAddr out = m.arg_ptr(2);
    if (out != 0) (void)m.write_ptr(out, 0);
    if (out == 0 || index != 0 || state.implicit_swap_chain == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    const u32 chain = state.implicit_swap_chain;
    (void)add_ref(chain);
    if (m.write_ptr(out, chain).is_err()) {
        (void)release(chain);
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    m.set_return(D3D_OK);
}

/// IDirect3DDevice9::Reset (slot 16).
void D3D9Manager::device_reset(Marshaler& m, u32 self,
                               DeviceState& state) {
    device_reset_common(m, self, state, m.arg_ptr(1), false, 0);
}

/// Reset / ResetEx. On an Ex device (Learn IDirect3DDevice9Ex::ResetEx and
/// "Feature Summary (Direct3D 9 for Windows Vista)") Reset "does not cause
/// surfaces, textures or state information to be lost": only the swap chain
/// is rebuilt, and a failure leaves the device hung-for-ResetEx instead of
/// lost.
void D3D9Manager::device_reset_common(Marshaler& m, u32 self,
                                      DeviceState& state,
                                      GuestAddr parameters_in, bool ex_call,
                                      GuestAddr fullscreen_mode) {
    if (parameters_in == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    if (state.in_scene) {
        // Windows rejects Reset between BeginScene and EndScene.
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    // Learn: callers must Release additional swap chains before Reset.
    if (!state.additional_swap_chains.empty()) {
        VITREO_TRACE("[d3d9] Reset -> INVALIDCALL "
                     "(%zu additional swap chain(s) still held)\n",
                     state.additional_swap_chains.size());
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    std::array<u8, D3DPRESENT_PARAMETERS_SIZE> parameters{};
    if (!read_guest_present_parameters(m, parameters_in, parameters)) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    if (state.ex) {
        const u32 ex_check = validate_present_parameters(
            parameters, ex_call, fullscreen_mode, m);
        if (ex_check != D3D_OK) {
            m.set_return(ex_check);
            return;
        }
    }
    if (!(state.ex && ex_call && fullscreen_mode != 0) &&
        !exclusive_size_allowed(parameters.data())) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }

    // Recorded work cannot outlive the swap chain it targets.
    d3d9_cs_drain(true);
    flush_render_pass(state);
    state.pipelines.clear();
    state.draw_reuse = {};
    state.vs_const_dirty = true;
    state.ps_const_dirty = true;
    state.ff_uniform_dirty = true;

    const u32 old_swap_chain = state.implicit_swap_chain;
    const u32 old_back_buffer = state.back_buffer_surface;
    const u32 old_depth = state.implicit_depth_stencil_surface;
    if (state.depth_stencil_surface != 0 &&
        state.depth_stencil_surface != old_depth) {
        (void)release(state.depth_stencil_surface);
    }
    state.implicit_swap_chain = 0;
    state.back_buffer_surface = 0;
    state.depth_stencil_surface = 0;
    state.implicit_depth_stencil_surface = 0;
    state.render_target_surface = 0;
    for (usize i = 1; i < state.render_target_surfaces.size(); ++i) {
        if (state.render_target_surfaces[i] != 0) {
            (void)release(state.render_target_surfaces[i]);
        }
    }
    state.render_target_surfaces = {};
    state.swap_chain.reset();
    for (u32 child : {old_swap_chain, old_back_buffer, old_depth}) {
        if (child != 0) destroy_object(child);
    }

    // Learn (SetCursorProperties): the cursor does not survive Reset.
    if (state.cursor_surface != 0) {
        const u32 cursor = state.cursor_surface;
        state.cursor_surface = 0;
        (void)release(cursor);
    }
    state.cursor_hotspot_x = 0;
    state.cursor_hotspot_y = 0;
    state.cursor_x = 0;
    state.cursor_y = 0;
    if (state.cursor_visible) {
        state.cursor_visible = false;
        if (m_cursor_visible_cb) m_cursor_visible_cb(false);
    }

    state.present_parameters = parameters;
    state.fullscreen_mode_width = 0;
    state.fullscreen_mode_height = 0;
    state.fullscreen_mode_refresh = 0;
    if (state.ex && ex_call && fullscreen_mode != 0) {
        (void)state_fullscreen_mode_from_guest(m, fullscreen_mode, state);
    }
    if (!build_presentation(self)) {
        // Windows leaves the device in the lost state when Reset fails,
        // and the application must call Reset again. Learn ResetEx: a
        // failed ResetEx leaves CheckDeviceState answering DEVICELOST
        // until a ResetEx succeeds.
        state.lost = true;
        std::fprintf(stderr,
                     "[d3d9] Reset failed; device 0x%08x is lost\n", self);
        m.set_return(state.ex ? D3DERR_DEVICELOST : D3DERR_INVALIDCALL);
        return;
    }
    if (!write_guest_present_parameters(m, parameters_in,
                                        state.present_parameters)) {
        state.lost = true;
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    // A mode change restarts the present-statistics sequence (Learn
    // GetPresentStatistics: D3DERR_PRESENT_STATISTICS_DISJOINT).
    state.implicit_present_stats.stats_sequence_started = false;
    if (state.ex) {
        // Ex: state survives; the viewport and scissor still cover the new
        // back buffer, as after CreateDevice.
        const u32 width = state.back_buffer_width();
        const u32 height = state.back_buffer_height();
        state.viewport = {0, 0, width, height, f32_bits(0.0f), f32_bits(1.0f)};
        state.scissor = {0, 0, static_cast<i32>(width),
                         static_cast<i32>(height)};
        state.in_scene = false;
        state.invalidate_draw_pipeline_reuse();
    } else {
        reset_device_state(self);
    }
    std::fprintf(stderr, "[d3d9] Reset device=0x%08x -> %ux%u windowed=%u\n",
                 self, state.back_buffer_width(), state.back_buffer_height(),
                 state.present_field(PP_WINDOWED));
    apply_exclusive_fullscreen(state);
    m.set_return(D3D_OK);
}

void* D3D9Manager::presentation_view_for(u32 window, u32& host_out) {
    host_out = window;
    PresentationHost host;
    if (m_presentation_host_resolver && window != 0 &&
        m_presentation_host_resolver(window, host) && host.host_hwnd != 0) {
        host_out = host.host_hwnd;
    }
    return m_presentation_view_resolver ? m_presentation_view_resolver(host_out)
                                        : nullptr;
}

bool D3D9Manager::resolve_present_rects(Marshaler& m, GuestAddr source_rect,
                                        GuestAddr dest_rect, u32 buffer_width,
                                        u32 buffer_height,
                                        const PresentationHost& host,
                                        PresentRects& out, bool& valid) {
    valid = true;
    const auto read_rect = [&](GuestAddr at, std::array<i64, 4>& rect) {
        for (usize i = 0; i < 4; ++i) {
            const auto value = m.read_u32(at + i * 4);
            if (value.is_err()) return false;
            rect[i] = static_cast<i32>(value.value());
        }
        return true;
    };
    // RECT {left, top, right, bottom}.
    std::array<i64, 4> src{0, 0, buffer_width, buffer_height};
    std::array<i64, 4> dst{0, 0, host.client_width, host.client_height};
    if ((source_rect != 0 && !read_rect(source_rect, src)) ||
        (dest_rect != 0 && !read_rect(dest_rect, dst))) {
        valid = false;
        return false;
    }
    if (src[2] <= src[0] || src[3] <= src[1] || dst[2] <= dst[0] ||
        dst[3] <= dst[1]) {
        return false;
    }
    // "If the rectangle exceeds the source surface, the rectangle is clipped
    // to the source surface"; the destination likewise to the client area.
    // Clipping one side trims the other in proportion, so the visible part
    // keeps the stretch the unclipped rectangles define.
    const long double scale_x = static_cast<long double>(dst[2] - dst[0]) /
                                static_cast<long double>(src[2] - src[0]);
    const long double scale_y = static_cast<long double>(dst[3] - dst[1]) /
                                static_cast<long double>(src[3] - src[1]);
    const auto clip = [](std::array<i64, 4>& a, std::array<i64, 4>& b,
                         long double bx_per_ax, long double by_per_ay,
                         i64 width, i64 height) {
        const auto scaled = [](i64 amount, long double per) {
            return static_cast<i64>(
                std::llround(static_cast<long double>(amount) * per));
        };
        if (a[0] < 0) { b[0] += scaled(-a[0], bx_per_ax); a[0] = 0; }
        if (a[1] < 0) { b[1] += scaled(-a[1], by_per_ay); a[1] = 0; }
        if (a[2] > width) { b[2] -= scaled(a[2] - width, bx_per_ax); a[2] = width; }
        if (a[3] > height) { b[3] -= scaled(a[3] - height, by_per_ay); a[3] = height; }
    };
    clip(src, dst, scale_x, scale_y, buffer_width, buffer_height);
    clip(dst, src, 1.0L / scale_x, 1.0L / scale_y, host.client_width,
         host.client_height);
    if (src[2] <= src[0] || src[3] <= src[1] || dst[2] <= dst[0] ||
        dst[3] <= dst[1] || src[0] < 0 || src[1] < 0 ||
        src[2] > static_cast<i64>(buffer_width) ||
        src[3] > static_cast<i64>(buffer_height)) {
        return false;
    }
    out.region = {static_cast<unsigned>(src[0]), static_cast<unsigned>(src[1]),
                  static_cast<unsigned>(src[2] - src[0]),
                  static_cast<unsigned>(src[3] - src[1])};
    // The destination is in the target window's client coordinates; the
    // presentation view is its host's client area.
    out.placement = {static_cast<int>(dst[0] + host.offset_x),
                     static_cast<int>(dst[1] + host.offset_y),
                     static_cast<unsigned>(dst[2] - dst[0]),
                     static_cast<unsigned>(dst[3] - dst[1]),
                     host.host_client_width, host.host_client_height};
    return true;
}

/// IDirect3DDevice9::Present (slot 17).
[[gnu::always_inline]]
void D3D9Manager::device_present(Marshaler& m, u32 self,
                                 DeviceState& state) {
    // Present(pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion) is
    // PresentEx with dwFlags 0 (Learn IDirect3DDevice9Ex::PresentEx).
    const PresentTarget target{state.swap_chain.get(), &state.present_parameters,
                               &state.implicit_present_stats,
                               state.presentation_host};
    m.set_return(present_chain(m, self, state, target, m.arg_ptr(1),
                               m.arg_ptr(2), static_cast<u32>(m.arg(3)),
                               m.arg_ptr(4), 0, "Present"));
}

u32 D3D9Manager::present_chain(Marshaler& m, u32 self, DeviceState& state,
                               const PresentTarget& target,
                               GuestAddr source_rect, GuestAddr dest_rect,
                               u32 dest_window, GuestAddr dirty_region,
                               u32 flags, const char* api) {
    namespace ex = sdk;
    (void)m;  // every argument arrives already read from the guest
    draw_capture_on_present();
    if (::vitreo::graphics::frame_rate_limit() != 0 && !state.in_scene &&
        (flags & sdk::D3DPRESENT_DONOTWAIT) == 0) {
        // The user's frame rate limit; the checks below see the device as it
        // is afterwards.
        const D3D9Manager::UnlockDuringBlockingCall unlocked;
        hold_frame_to_limit(reinterpret_cast<std::uintptr_t>(target.present_parameters));
    }
    const auto field = [&](usize offset) {
        u32 value = 0;
        std::memcpy(&value, target.present_parameters->data() + offset,
                    sizeof(value));
        return value;
    };
    // An Ex device is lost only after a failed Reset / ResetEx (Learn
    // ResetEx: then only ResetEx, CheckDeviceState or Release are valid).
    if (state.lost) {
        VITREO_TRACE("[d3d9] %s -> DEVICELOST (device already lost)\n", api);
        return D3DERR_DEVICELOST;
    }
    // Learn "Feature Summary (Direct3D 9 for Windows Vista)": an Ex device
    // is lost only when the hardware hangs or the driver stops; a hung
    // device answers DEVICEHUNG until ResetEx.
    if (state.ex && state.hung) return ex::D3DERR_DEVICEHUNG;
    if (state.in_scene) {
        // Present is only legal outside a BeginScene/EndScene pair.
        VITREO_TRACE("[d3d9] %s -> INVALIDCALL "
                     "(inside BeginScene/EndScene)\n", api);
        return D3DERR_INVALIDCALL;
    }
    const u32 swap_effect = field(PP_SWAP_EFFECT);
    const bool windowed = field(PP_WINDOWED) != 0;
    if (state.ex) {
        const u32 rule = d3d9ex_present_flags_rule(flags, swap_effect,
                                                   windowed);
        if (rule != D3D_OK) return rule;
        // Learn D3DSWAPEFFECT / PresentEx: with FLIPEX the rectangles,
        // the override window and the dirty region must be NULL.
        if (swap_effect == ex::D3DSWAPEFFECT_FLIPEX &&
            (source_rect != 0 || dest_rect != 0 || dest_window != 0 ||
             dirty_region != 0)) {
            return D3DERR_INVALIDCALL;
        }
    }
    ::vitreo::graphics::BackendSwapChain* const chain = target.backend;
    if (chain == nullptr || !chain->valid()) {
        VITREO_TRACE("[d3d9] %s -> %s (no swap chain)\n", api,
                     state.ex ? "DEVICEHUNG" : "DEVICELOST");
        if (state.ex) {
            state.hung = true;
            return ex::D3DERR_DEVICEHUNG;
        }
        state.lost = true;
        return D3DERR_DEVICELOST;
    }
    // A windowed present is a blit (Learn IDirect3DDevice9::Present): the
    // source rectangle of the back buffer (NULL: all of it) is stretched
    // into the destination rectangle of the target window's client area
    // (NULL: all of it), the target being hDestWindowOverride or else
    // hDeviceWindow; both rectangles are clipped. pDirtyRegion is an
    // optimization hint the implementation may ignore by presenting the
    // whole source rectangle. A full-screen chain flips the whole buffer.
    u32 device_window = field(PP_DEVICE_WINDOW);
    if (device_window == 0) device_window = state.focus_window;
    const u32 target_window = dest_window != 0 ? dest_window : device_window;
    PresentRects rects;
    bool placed = false;
    PresentationHost host;
    if (windowed && target_window != 0 && m_presentation_host_resolver &&
        m_presentation_host_resolver(target_window, host) &&
        host.host_hwnd != 0) {
        bool rects_valid = true;
        placed = resolve_present_rects(m, source_rect, dest_rect,
                                       field(PP_BACK_BUFFER_WIDTH),
                                       field(PP_BACK_BUFFER_HEIGHT), host,
                                       rects, rects_valid);
        if (!rects_valid) return D3DERR_INVALIDCALL;
        if (!placed) {
            // Nothing of the source lands in the client area: the call
            // succeeds and counts, with nothing to show.
            flush_render_pass(state);
            ++target.stats->present_count;
            return D3D_OK;
        }
    }
    if (d3d9_sequence_diag_enabled() && state.diagnostic_frame <= 8) {
        std::fprintf(stderr,
                     "[d3d9-sequence] frame=%llu present draws=%u\n",
                     static_cast<unsigned long long>(
                         state.diagnostic_frame),
                     state.diagnostic_draw);
    }
    const auto present_start = std::chrono::steady_clock::now();
    // Present submits what is left itself.
    state.draws_since_submit = 0;
    flush_render_pass(state);
    // A Present is a synchronization point for shared resources other
    // processes opened (d3d9_sharing.cpp): publish what this frame wrote.
    if (m_backend != nullptr) (void)m_backend->publish_shared_writes();
    // Learn "Feature Summary (Direct3D 9 for Windows Vista)": an Ex device
    // whose presentation area is minimized or hidden returns
    // S_PRESENT_OCCLUDED from Present / PresentEx; nothing is shown.
    if (state.ex) {
        const WindowPresentState window_state =
            present_window_state(state, dest_window);
        if (window_state == WindowPresentState::Occluded) {
            return ex::S_PRESENT_OCCLUDED;
        }
    }
    // Learn D3DPRESENT: DONOTWAIT returns D3DERR_WASSTILLDRAWING instead of
    // waiting while the hardware is busy (the present queue is full).
    if ((flags & ex::D3DPRESENT_DONOTWAIT) != 0 && chain->present_would_block()) {
        return ex::D3DERR_WASSTILLDRAWING;
    }
    // After the render pass is flushed, before the drawable blit: this is
    // the only point where the back buffer holds the finished frame and is
    // still readable.
    if (d3d9_frame_dump_pending()) {
        d3d9_frame_dump_write(*chain);
    }
    PresentStatsState& stats = *target.stats;
    // Learn D3DPRESENT_DONOTFLIP: the frame is submitted without a flip;
    // GetLastPresentCount still counts the call.
    if (state.ex && (flags & ex::D3DPRESENT_DONOTFLIP) != 0) {
        ++stats.present_count;
        return D3D_OK;
    }
    const auto submit_start = std::chrono::steady_clock::now();
    const u32 interval = field(PP_PRESENTATION_INTERVAL);
    // Learn D3DPRESENT_FORCEIMMEDIATE: this frame is presented as
    // D3DPRESENT_INTERVAL_IMMEDIATE whatever the swap chain's interval.
    const u32 sync = (state.ex && (flags & ex::D3DPRESENT_FORCEIMMEDIATE) != 0)
                         ? 0u
                         : effective_present_sync(interval);
    // Learn IDirect3DDevice9Ex::SetMaximumFrameLatency: the frames this
    // device may queue (a plain D3D9 device keeps the default of 3).
    ::vitreo::graphics::set_present_frame_latency(
        state.ex ? state.maximum_frame_latency
                 : ::vitreo::graphics::kDefaultFrameLatency);

    bool present_ok = false;
    {
        // present() ends in MetalSubmitQueue::submit(), which sleeps on
        // vblank/backpressure. Holding the single D3D9 lock across that
        // sleep is what pinned the guest to ~0.8 cores: every other thread
        // touching D3D9 queued behind an owner that was not running.
        ::vitreo::graphics::BackendSwapChain* presenter = chain;
        ::vitreo::graphics::BackendTexture2D* source = nullptr;
        if (placed && target.presentation_host != 0 &&
            host.host_hwnd != target.presentation_host) {
            // hDestWindowOverride in another native view: that view's own
            // presenter shows this chain's back buffer.
            auto& slot = state.host_presenters[host.host_hwnd];
            if (!slot && m_presentation_view_resolver && m_backend != nullptr) {
                ::vitreo::graphics::BackendSwapChainDesc desc = chain->desc();
                desc.native_view = m_presentation_view_resolver(host.host_hwnd);
                desc.depth_stencil = false;
                desc.sample_count = 1;
                desc.preserve_sibling_metal_layers = true;
                if (desc.native_view != nullptr) {
                    slot = m_backend->create_swap_chain(desc);
                }
            }
            source = chain->color_target();
            presenter = slot && slot->valid() ? slot.get() : nullptr;
            if (presenter == nullptr || source == nullptr ||
                source->desc().sample_count > 1) {
                d3d9_log_unimplemented_once(
                    "d3d9!Present",
                    "hDestWindowOverride in another top-level window for a "
                    "multisampled or unpresentable swap chain");
                return D3DERR_INVALIDCALL;
            }
        }
        D3D9Manager::UnlockDuringBlockingCall unlocked;
        if (placed) {
            present_ok = presenter->present_texture_placed(
                source, rects.region, rects.placement, sync, 0);
        } else {
            chain->clear_present_placement();
            present_ok = chain->present(sync, 0);
        }
    }
    if (!present_ok) {
        VITREO_TRACE("[d3d9] %s failed; device 0x%08x is %s\n", api, self,
                     state.ex ? "hung" : "lost");
        if (state.ex) {
            state.hung = true;
            return ex::D3DERR_DEVICEHUNG;
        }
        state.lost = true;
        return D3DERR_DEVICELOST;
    }
    ++stats.present_count;
    stats.shown_present_id = stats.present_count;
    stats.shown_refresh_count = static_cast<u32>(vblank_index_now());
    const bool perf_diag =
        switches::d3d9::graphics_perf_diag.enabled();
    if (perf_diag) {
        static auto previous_present_start = present_start;
        const auto frame_gap_us = std::chrono::duration_cast<
            std::chrono::microseconds>(present_start - previous_present_start)
                                      .count();
        previous_present_start = present_start;
        if (frame_gap_us >= 25000) {
            std::fprintf(stderr,
                         "[graphics-perf] d3d9 inter-present gap %.3f ms\n",
                         static_cast<double>(frame_gap_us) / 1000.0);
        }
        const auto present_us = std::chrono::duration_cast<
            std::chrono::microseconds>(std::chrono::steady_clock::now() -
                                      present_start)
                                    .count();
        if (present_us >= 25000) {
            std::fprintf(stderr,
                         "[graphics-perf] d3d9 %s %.3f ms\n", api,
                         static_cast<double>(present_us) / 1000.0);
        }
    }
    // Rate-limit: TRACE once, then every 256th Present for bring-up.
    static u32 present_count = 0;
    ++present_count;
    if (present_count == 1 || (present_count & 0xFFu) == 0) {
        VITREO_TRACE("[d3d9] %s ok #%u device=0x%08x\n", api, present_count,
                     self);
    }
    ::vitreo::graphics::note_present_api(::vitreo::graphics::PresentApi::Direct3D9);
    diagnostics::phase_note_present();
    {
        const auto now = std::chrono::steady_clock::now();
        const u64 ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                now - present_start)
                .count());
        const u64 submit_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                now - submit_start)
                .count());
        diagnostics::phase_add_present_wall(ns);
        diagnostics::phase_add_present_submit_wall(submit_ns);
        diagnostics::perf_add_graphics_ns(ns);
    }
    // Learn S_PRESENT_MODE_CHANGED reports a display mode change the device
    // did not make; Vitreo's adapter mode changes only through this device
    // (exclusive CreateDevice / Reset), so there is none to report.
    return D3D_OK;
}

/// IDirect3DDevice9::GetBackBuffer (slot 18).
[[gnu::always_inline]]
void D3D9Manager::device_get_back_buffer(Marshaler& m, DeviceState& state) {
    // Learn: iSwapChain is the same CreateDevice-implicit ordinal as
    // GetSwapChain / GetNumberOfSwapChains (multihead NumberOfAdaptersInGroup),
    // not CreateAdditionalSwapChain. Additional chains return their back
    // buffer via IDirect3DSwapChain9::GetBackBuffer on the COM pointer
    // from CreateAdditionalSwapChain.
    const u32 swap_chain = static_cast<u32>(m.arg(1));
    const u32 back_buffer = static_cast<u32>(m.arg(2));
    const u32 type = static_cast<u32>(m.arg(3));
    const GuestAddr out = m.arg_ptr(4);
    if (out != 0) (void)m.write_ptr(out, 0);
    if (swap_chain != 0 || back_buffer != 0 ||
        type != D3DBACKBUFFER_TYPE_MONO || out == 0 ||
        state.back_buffer_surface == 0) {
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    (void)add_ref(state.back_buffer_surface);
    if (m.write_ptr(out, state.back_buffer_surface).is_err()) {
        (void)release(state.back_buffer_surface);
        m.set_return(D3DERR_INVALIDCALL);
        return;
    }
    m.set_return(D3D_OK);
}

/// IDirect3DDevice9 vtable slots: CreateAdditionalSwapChain, GetSwapChain,
/// GetNumberOfSwapChains, Reset, Present and GetBackBuffer.
void D3D9Manager::dispatch_device_swap_chain(Marshaler& m, usize slot,
                                             u32 self, DeviceState& state) {
    switch (slot) {
    case 13: // CreateAdditionalSwapChain
        device_create_additional_swap_chain(m, self, state);
        return;

    case 14: // GetSwapChain
        device_get_swap_chain(m, state);
        return;

    case 15: // GetNumberOfSwapChains
        // Learn: returns the number of implicit swap chains created by
        // CreateDevice -- not chains from CreateAdditionalSwapChain.
        m.set_return(1u);
        return;

    case 16: // Reset
        device_reset(m, self, state);
        return;

    case 17: // Present
        device_present(m, self, state);
        return;

    case 18: // GetBackBuffer
        device_get_back_buffer(m, state);
        return;
    }
}

} // namespace vitreo::winapi::d3d9

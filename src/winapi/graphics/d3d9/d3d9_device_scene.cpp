// SPDX-License-Identifier: LGPL-2.1-only
/// @file d3d9_device_scene.cpp
/// @brief IDirect3DDevice9 render-target / depth binding, scene bracketing
///        and Clear.
///
/// Vtable slots 37-43 of IDirect3DDevice9, routed here from
/// `D3D9Manager::dispatch_device` in d3d9_device_dispatch.cpp.

#include "winapi/graphics/d3d9/d3d9_state.hpp"
#include "winapi/graphics/d3d9/d3d9_switches.hpp"
#include "winapi/graphics/d3d9/d3d9_cs.hpp"
#include "winapi/graphics/d3d9/d3d9_device_internal.hpp"
#include "winapi/graphics/d3d9/d3d9_draw_internal.hpp"

#include "core/memory/guest_memory.hpp"
#include "winapi/core/marshaler.hpp"
#include <vector>
#include <algorithm>
#include <vitreo/diagnostics.hpp>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace vitreo::winapi::inline d3d9 {

namespace {

[[nodiscard]] bool d3d9_clear_diag_enabled() noexcept {
    return switches::d3d9::d3d9_clear_diag.enabled();
}

/// Unpack a D3DCOLOR (ARGB) into the linear RGBA the backend clear takes.
[[nodiscard]] std::array<float, 4> unpack_d3dcolor(u32 color) {
    const auto channel = [](u32 value) {
        return static_cast<float>(value & 0xFF) / 255.0f;
    };
    return {channel(color >> 16), channel(color >> 8), channel(color),
            channel(color >> 24)};
}

/// A clear rectangle as left, top, right, bottom.
using ClearArea = std::array<i64, 4>;

/// Intersect @p a with @p b in place.
[[gnu::always_inline]] inline void clip_clear_area(ClearArea& a, const ClearArea& b) {
    a = {std::max(a[0], b[0]), std::max(a[1], b[1]), std::min(a[2], b[2]),
         std::min(a[3], b[3])};
}

/// Clip @p a to the clear region and keep it as x, y, width, height when
/// anything of it is left.
[[gnu::always_inline]] inline void add_clear_area(std::vector<std::array<u32, 4>>& areas,
                                                  const ClearArea& region, ClearArea a) {
    clip_clear_area(a, region);
    if (a[2] > a[0] && a[3] > a[1]) {
        areas.push_back({static_cast<u32>(a[0]), static_cast<u32>(a[1]),
                         static_cast<u32>(a[2] - a[0]),
                         static_cast<u32>(a[3] - a[1])});
    }
}

} // namespace

/// One IDirect3DDevice9 scene call: the manager, the marshaled arguments and
/// the device, with one phase per vtable slot.
struct D3D9Manager::SceneDispatch {
    D3D9Manager& mgr;
    Marshaler& m;
    DeviceState& state;

    /// Clear's decoded arguments and the values its phases hand on.
    struct ClearCall {
        u32 rect_count{0};
        GuestAddr rects{0};
        u32 flags{0};
        u32 color{0};
        u32 rt_w{0};
        u32 rt_h{0};
        u32 rt_level{0};
        std::vector<std::array<u32, 4>> areas;
        bool to_back_buffer{false};
        ::vitreo::graphics::BackendTexture2D* rt_color{nullptr};
        std::array<::vitreo::graphics::BackendTexture2D*, 4> rt_colors{};
        u32 stencil{0};
        float depth_value{1.0f};
        bool partial{false};
        std::array<std::array<u8, 16>, 4> color_texels{};
        std::array<unsigned, 4> color_texel_bytes{};
        std::array<unsigned, 4> color_levels{};
        std::array<::vitreo::graphics::BackendTexture2D*, 4> partial_targets{};
        DepthAttachment depth;
        bool clear_depth{false};
        bool clear_stencil{false};
        std::vector<std::array<u32, 4>> depth_rects;
    };

    [[gnu::always_inline]] void set_render_target() {
        const u32 index = static_cast<u32>(m.arg(1));
        const u32 surface = static_cast<u32>(m.arg(2));
        if (index >= state.render_target_surfaces.size()) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        // Windows forbids detaching render target 0.
        if (surface == 0 && index == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        ComObject* target = nullptr;
        if (surface != 0) {
            target = mgr.find(surface, D3D9InterfaceId::Surface);
            if (target == nullptr || !target->surface ||
                (surface != state.back_buffer_surface &&
                 (target->surface->usage & D3DUSAGE_RENDERTARGET) == 0)) {
                VITREO_TRACE("[d3d9] SetRenderTarget[%u] rejected surface "
                             "0x%08x (back=0x%08x found=%u state=%u "
                             "usage=0x%08x)\n",
                             index, surface, state.back_buffer_surface,
                             target != nullptr ? 1u : 0u,
                             target != nullptr && target->surface ? 1u : 0u,
                             target != nullptr && target->surface
                                 ? target->surface->usage
                                 : 0u);
                m.set_return(D3DERR_INVALIDCALL);
                return;
            }
        }
        if (state.render_target_surfaces[index] != surface) {
            mgr.flush_render_pass(state);
            // The implicit back buffer's base reference is device ownership,
            // not the slot-0 binding. Other surfaces acquire a binding ref.
            if (surface != 0 && surface != state.back_buffer_surface) {
                (void)mgr.add_ref(surface);
            }
            if (state.render_target_surfaces[index] != 0 &&
                state.render_target_surfaces[index] !=
                    state.back_buffer_surface) {
                (void)mgr.release(state.render_target_surfaces[index]);
            }
            state.render_target_surfaces[index] = surface;
            if (index == 0) state.render_target_surface = surface;
            state.invalidate_draw_pipeline_reuse();
            if (index == 0 && surface == state.back_buffer_surface) {
                VITREO_TRACE("[d3d9] SetRenderTarget -> back buffer 0x%08x\n",
                             surface);
            } else if (surface != 0) {
                VITREO_TRACE("[d3d9] SetRenderTarget[%u] -> 0x%08x %ux%u fmt=%u "
                             "(texture/offscreen)\n",
                             index, surface, target->surface->width,
                             target->surface->height, target->surface->format);
            }
        }
        mgr.draw_capture_note("V target %u %08x\n", index, surface);
        // Target 0 takes the viewport and the scissor rectangle along to its
        // full size, also when it is the surface already bound; targets 1 to
        // 3 leave both alone (tools/oracle_probe/d3d9_viewport_reset_probe).
        if (index == 0) {
            state.viewport = {0u, 0u, target->surface->width,
                              target->surface->height, f32_bits(0.0f),
                              f32_bits(1.0f)};
            state.scissor = {0, 0, static_cast<i32>(target->surface->width),
                             static_cast<i32>(target->surface->height)};
        }
        m.set_return(D3D_OK);
    }

    [[gnu::always_inline]] void get_render_target() {
        const u32 index = static_cast<u32>(m.arg(1));
        const GuestAddr out = m.arg_ptr(2);
        if (index >= state.render_target_surfaces.size() || out == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        const u32 surface = state.render_target_surfaces[index];
        if (surface == 0) {
            (void)m.write_ptr(out, 0);
            m.set_return(D3DERR_NOTAVAILABLE);
            return;
        }
        (void)mgr.add_ref(surface);
        if (m.write_ptr(out, surface).is_err()) {
            (void)mgr.release(surface);
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
    }

    [[gnu::always_inline]] void set_depth_stencil_surface() {
        const u32 surface = static_cast<u32>(m.arg(1));
        if (surface != 0) {
            ComObject* target = mgr.find(surface, D3D9InterfaceId::Surface);
            if (target == nullptr || !target->surface ||
                (target->surface->usage & D3DUSAGE_DEPTHSTENCIL) == 0) {
                m.set_return(D3DERR_INVALIDCALL);
                return;
            }
        }
        if (state.depth_stencil_surface == surface) {
            m.set_return(D3D_OK);
            return;
        }
        // The automatic depth stencil's base reference is device ownership,
        // not the binding, as for the back buffer.
        if (surface != 0 && surface != state.implicit_depth_stencil_surface) {
            (void)mgr.add_ref(surface);
        }
        mgr.flush_render_pass(state);
        if (state.depth_stencil_surface != 0 &&
            state.depth_stencil_surface != state.implicit_depth_stencil_surface) {
            (void)mgr.release(state.depth_stencil_surface);
        }
        state.depth_stencil_surface = surface;
        state.invalidate_draw_pipeline_reuse();
        m.set_return(D3D_OK);
    }

    [[gnu::always_inline]] void get_depth_stencil_surface() {
        const GuestAddr out = m.arg_ptr(1);
        if (out == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        (void)m.write_ptr(out, 0);
        if (state.depth_stencil_surface == 0) {
            // Documented: no depth stencil is not an error.
            m.set_return(D3DERR_NOTFOUND_D3D);
            return;
        }
        (void)mgr.add_ref(state.depth_stencil_surface);
        if (m.write_ptr(out, state.depth_stencil_surface).is_err()) {
            (void)mgr.release(state.depth_stencil_surface);
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        m.set_return(D3D_OK);
    }

    [[gnu::always_inline]] void begin_scene() {
        if (state.lost) {
            m.set_return(D3DERR_DEVICELOST);
            return;
        }
        if (state.in_scene) {
            // Windows rejects a nested BeginScene.
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        state.in_scene = true;
        ++state.diagnostic_frame;
        state.diagnostic_draw = 0;
        if (d3d9_sequence_diag_enabled() && state.diagnostic_frame <= 8) {
            std::fprintf(stderr, "[d3d9-sequence] frame=%llu begin\n",
                         static_cast<unsigned long long>(
                             state.diagnostic_frame));
        }
        m.set_return(D3D_OK);
    }

    [[gnu::always_inline]] void end_scene() {
        if (!state.in_scene) {
            // Windows rejects EndScene without a matching BeginScene.
            m.set_return(D3DERR_INVALIDCALL);
            return;
        }
        state.in_scene = false;
        if (d3d9_sequence_diag_enabled() && state.diagnostic_frame <= 8) {
            std::fprintf(stderr,
                         "[d3d9-sequence] frame=%llu end draws=%u\n",
                         static_cast<unsigned long long>(
                             state.diagnostic_frame),
                         state.diagnostic_draw);
        }
        // Everything the scene recorded becomes visible to Present here.
        mgr.flush_render_pass(state);
        m.set_return(D3D_OK);
    }

    /// Clear's off-screen transfer log and frame-sequence log.
    [[gnu::always_inline]] void clear_log_call(const ClearCall& c) {
        if (const bool xfer = switches::d3d9::d3d9_xfer_log.enabled();
            xfer && state.render_target_surface != state.back_buffer_surface) {
            // Off-screen clears next to the StretchRect log (thumbnail passes).
            static int shown = 0;
            if (shown++ < 4000) {
                std::fprintf(stderr, "[d3d9-xfer] Clear rt=%08x flags=0x%x color=0x%08x rects=%u\n",
                             state.render_target_surface, c.flags, c.color, c.rect_count);
            }
        }
        if (d3d9_sequence_diag_enabled() && state.diagnostic_frame <= 8) {
            std::fprintf(stderr,
                         "[d3d9-sequence] frame=%llu clear after-draw=%u "
                         "rects=%u flags=0x%x color=0x%08x\n",
                         static_cast<unsigned long long>(
                             state.diagnostic_frame),
                         state.diagnostic_draw, c.rect_count, c.flags, c.color);
        }
    }

    /// Device and argument checks; false when the return value is set.
    [[gnu::always_inline]] bool clear_validate(const ClearCall& c) {
        if (state.lost) {
            m.set_return(D3DERR_DEVICELOST);
            return false;
        }
        // Windows requires the count and the pointer to agree.
        if ((c.rect_count == 0) != (c.rects == 0)) {
            m.set_return(D3DERR_INVALIDCALL);
            return false;
        }
        if (c.flags == 0 ||
            (c.flags & ~(D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER |
                         D3DCLEAR_STENCIL)) != 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return false;
        }
        // Clearing depth or stencil without one attached is invalid.
        if ((c.flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) != 0 &&
            state.depth_stencil_surface == 0) {
            m.set_return(D3DERR_INVALIDCALL);
            return false;
        }
        return true;
    }

    /// The clear area: the viewport clipped to the target (and the scissor
    /// rectangle), intersected with each pRects entry. False when the return
    /// value is set.
    [[gnu::always_inline]] bool clear_collect_areas(ClearCall& c) {
        // Learn IDirect3DDevice9::Clear: pRects == NULL clears the entire
        // VIEWPORT rectangle, and every rectangle is clipped to the viewport;
        // with D3DRS_SCISSORTESTENABLE the scissor rectangle clips it too.
        // The Sims 3 renders a thumbnail twice side by side into one target,
        // clearing the left viewport black and the right one white, and
        // recovers alpha from the pair; clearing the whole target wiped the
        // black half and every portrait came out grey.
        c.rt_w = state.back_buffer_width();
        c.rt_h = state.back_buffer_height();
        c.rt_level = 0;
        if (state.render_target_surface != 0 &&
            state.render_target_surface != state.back_buffer_surface) {
            if (ComObject* rt = mgr.find(state.render_target_surface, D3D9InterfaceId::Surface);
                rt != nullptr && rt->surface) {
                c.rt_w = rt->surface->width;
                c.rt_h = rt->surface->height;
                c.rt_level = rt->surface->level;
            }
        }
        ClearArea region{static_cast<i64>(state.viewport[0]), static_cast<i64>(state.viewport[1]),
                         static_cast<i64>(state.viewport[0]) + state.viewport[2],
                         static_cast<i64>(state.viewport[1]) + state.viewport[3]};
        clip_clear_area(region, {0, 0, c.rt_w, c.rt_h});
        if (const u32* const scissor_test = state.render_states.find(
                d3d9_draw_detail::D3DRS_SCISSORTESTENABLE);
            scissor_test != nullptr && *scissor_test != 0) {
            clip_clear_area(region, {state.scissor[0], state.scissor[1], state.scissor[2],
                                     state.scissor[3]});
        }
        if (c.rect_count == 0) {
            add_clear_area(c.areas, region, region);
        }
        for (u32 i = 0; i < c.rect_count; ++i) {
            i32 r[4] = {};
            if (m.memory().read_bytes(c.rects + i * 16u, reinterpret_cast<Byte*>(r),
                                      sizeof(r)).is_err()) {
                m.set_return(D3DERR_INVALIDCALL);
                return false;
            }
            add_clear_area(c.areas, region, {r[0], r[1], r[2], r[3]});
        }
        if (c.areas.empty()) {
            // Nothing of the target lies inside the clear area.
            m.set_return(D3D_OK);
            return false;
        }
        return true;
    }

    /// Resolve the bound colour targets and read the depth and stencil
    /// values.
    [[gnu::always_inline]] void clear_resolve_targets(ClearCall& c) {
        c.to_back_buffer =
            state.render_target_surface == 0 ||
            state.render_target_surface == state.back_buffer_surface;
        c.rt_color =
            mgr.resolve_render_target_color(state.render_target_surface,
                                            state.back_buffer_surface);
        c.rt_colors[0] = c.rt_color;
        for (u32 slot = 1; slot < c.rt_colors.size(); ++slot) {
            const u32 surface = state.render_target_surfaces[slot];
            if (surface == 0) continue;
            c.rt_colors[slot] =
                mgr.resolve_render_target_color(surface, state.back_buffer_surface);
        }
        const u32 depth_bits = static_cast<u32>(m.arg(5));
        c.stencil = static_cast<u32>(m.arg(6));
        c.depth_value = 1.0f;
        std::memcpy(&c.depth_value, &depth_bits, sizeof(c.depth_value));
    }

    /// A TARGET clear needs every bound colour target clearable. False when
    /// the return value is set.
    [[gnu::always_inline]] bool clear_check_targets(const ClearCall& c) {
        if ((c.flags & D3DCLEAR_TARGET) != 0) {
            if (c.to_back_buffer) {
                if (!state.swap_chain || !state.swap_chain->valid()) {
                    state.lost = true;
                    m.set_return(D3DERR_DEVICELOST);
                    return false;
                }
            } else if (c.rt_color == nullptr || !c.rt_color->valid()) {
                VITREO_TRACE("[d3d9] Clear: bound render target has no "
                             "clearable shared-core texture\n");
                m.set_return(D3DERR_INVALIDCALL);
                return false;
            }
            for (u32 slot = 1; slot < c.rt_colors.size(); ++slot) {
                if (state.render_target_surfaces[slot] != 0 &&
                    (c.rt_colors[slot] == nullptr ||
                     !c.rt_colors[slot]->valid())) {
                    VITREO_TRACE("[d3d9] Clear: render target %u has no "
                                 "clearable shared-core texture\n",
                                 slot);
                    m.set_return(D3DERR_INVALIDCALL);
                    return false;
                }
            }
        }
        return true;
    }

    /// Report a clear that covers more than Windows clears, a few times.
    static void clear_report_widened(const ClearCall& c, const char* what) {
        static int reported = 0;
        if (reported++ < 4) {
            std::fprintf(stderr,
                         "[vitreo] UNIMPLEMENTED d3d9!Clear: a %ux%u part of %s "
                         "(all of it is cleared)\n",
                         c.areas[0][2], c.areas[0][3], what);
        }
    }

    /// Whether the clear area is all of a @p width x @p height surface.
    [[nodiscard]] static bool clear_covers(const std::vector<std::array<u32, 4>>& areas,
                                           u32 width, u32 height) {
        return areas.size() == 1 && areas[0] == std::array<u32, 4>{0, 0, width, height};
    }

    /// Decide whether the colour clear is partial, with each target's clear
    /// texel, or covers the whole targets.
    [[gnu::always_inline]] void clear_plan_color(ClearCall& c) {
        if ((c.flags & D3DCLEAR_TARGET) == 0 || clear_covers(c.areas, c.rt_w, c.rt_h)) {
            return;
        }
        // A partial clear is a fill per rectangle, which needs single-sample
        // textures in a format whose clear texel is known.
        const char* widened = nullptr;
        for (u32 slot = 0; slot < c.rt_colors.size() && widened == nullptr; ++slot) {
            const u32 bound =
                slot == 0 ? state.render_target_surface : state.render_target_surfaces[slot];
            const u32 surface_id = slot == 0 && bound == 0 ? state.back_buffer_surface : bound;
            if (surface_id == 0) continue;
            ComObject* surface = mgr.find(surface_id, D3D9InterfaceId::Surface);
            ::vitreo::graphics::BackendTexture2D* target = c.rt_colors[slot];
            if (slot == 0 && c.to_back_buffer && surface != nullptr && surface->surface) {
                target = surface->surface->swap_chain_color;
            }
            if (target == nullptr) {
                widened = "a render target without a texture";
            } else if (target->desc().sample_count > 1) {
                widened = "a multisampled render target";
            } else if (surface == nullptr || !surface->surface ||
                       !d3d9_encode_clear_texel(surface->surface->format,
                                                target->desc().pixel_format,
                                                unpack_d3dcolor(c.color), c.color,
                                                c.color_texels[slot],
                                                c.color_texel_bytes[slot])) {
                widened = "a render target whose format has no clear texel";
            } else {
                c.color_levels[slot] = slot == 0 ? c.rt_level : surface->surface->level;
                c.partial_targets[slot] = target;
            }
        }
        c.partial = widened == nullptr;
        if (widened != nullptr) clear_report_widened(c, widened);
    }

    /// Which planes of the bound depth stencil surface are cleared, and where.
    [[gnu::always_inline]] void clear_plan_depth(ClearCall& c) {
        if ((c.flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) == 0) return;
        c.depth = mgr.depth_attachment(state);
        if (c.depth.texture == nullptr) return;
        c.clear_depth = (c.flags & D3DCLEAR_ZBUFFER) != 0;
        c.clear_stencil = (c.flags & D3DCLEAR_STENCIL) != 0 && c.depth.has_stencil;
        if (!c.clear_depth && !c.clear_stencil) {
            c.depth = {};
            return;
        }
        if (clear_covers(c.areas, c.depth.width, c.depth.height)) return;
        if (c.depth.texture->desc().sample_count > 1) {
            // Only the render target's own extent matters: everything of the
            // surface that can be seen is cleared when that is covered.
            if (!clear_covers(c.areas, c.rt_w, c.rt_h)) {
                clear_report_widened(c, "a multisampled depth stencil surface");
            }
            return;
        }
        const ClearArea all{0, 0, c.depth.width, c.depth.height};
        for (const auto& a : c.areas) {
            add_clear_area(c.depth_rects, all,
                           {a[0], a[1], static_cast<i64>(a[0]) + a[2],
                            static_cast<i64>(a[1]) + a[3]});
        }
        if (c.depth_rects.empty()) c.depth = {};
    }

    /// Cube face a bound surface renders to (0 when it has none).
    [[gnu::always_inline]] unsigned clear_slice_for(u32 surface_id) {
        if (surface_id == 0) return 0;
        ComObject* surface_entry =
            mgr.find(surface_id, D3D9InterfaceId::Surface);
        if (surface_entry == nullptr || !surface_entry->surface) return 0;
        return surface_entry->surface->face;
    }

    /// Copy the clear into the worker snapshot and hand it any open pass.
    [[gnu::always_inline]] void clear_fill_snapshot(ClearCall& c, D3d9ClearSnapshot& snap) {
        snap.manager = &mgr;
        snap.swap_chain = state.swap_chain.get();
        snap.rt_color = c.rt_color;
        snap.rt_colors = c.rt_colors;
        snap.rt_color_slices[0] = clear_slice_for(state.render_target_surface);
        for (u32 slot = 1; slot < snap.rt_color_slices.size(); ++slot) {
            snap.rt_color_slices[slot] =
                clear_slice_for(state.render_target_surfaces[slot]);
        }
        snap.flags = c.flags;
        snap.color = unpack_d3dcolor(c.color);
        snap.depth = c.depth_value;
        snap.stencil = c.stencil;
        snap.to_back_buffer = c.to_back_buffer;
        snap.depth_target = c.depth.texture;
        snap.depth_level = c.depth.level;
        snap.depth_slice = c.depth.slice;
        snap.clear_depth = c.clear_depth;
        snap.clear_stencil = c.clear_stencil;
        snap.depth_rects = std::move(c.depth_rects);
        snap.partial = c.partial;
        if (c.partial) {
            snap.rt_colors = c.partial_targets;
            snap.rects = std::move(c.areas);
            snap.color_texels = c.color_texels;
            snap.color_texel_bytes = c.color_texel_bytes;
            snap.rt_color_levels = c.color_levels;
        }
        if (state.render_pass) {
            snap.pass_to_end = std::move(state.render_pass);
            state.render_pass_color = nullptr;
        }
    }

    /// Rate-limited trace of TARGET clears.
    [[gnu::always_inline]] void clear_trace_target(const ClearCall& c) {
        if ((c.flags & D3DCLEAR_TARGET) != 0 && c.to_back_buffer) {
            static u32 clear_bb_trace = 0;
            ++clear_bb_trace;
            if (clear_bb_trace <= 32 || (clear_bb_trace & 0xFFu) == 0) {
                VITREO_TRACE(
                    "[d3d9] Clear TARGET backbuffer #%u color=0x%08x "
                    "flags=0x%x after-draw=%u "
                    "in_scene=%u frame=%llu\n",
                    clear_bb_trace, c.color, c.flags,
                    state.diagnostic_draw, state.in_scene ? 1u : 0u,
                    static_cast<unsigned long long>(
                        state.diagnostic_frame));
            }
        } else if ((c.flags & D3DCLEAR_TARGET) != 0) {
            static u32 clear_tex_trace = 0;
            ++clear_tex_trace;
            if (clear_tex_trace <= 16 || (clear_tex_trace & 0xFFu) == 0) {
                ComObject* rt = mgr.find(state.render_target_surface,
                                         D3D9InterfaceId::Surface);
                const u32 w = rt && rt->surface ? rt->surface->width : 0;
                const u32 h = rt && rt->surface ? rt->surface->height : 0;
                const u32 fmt =
                    rt && rt->surface ? rt->surface->format : 0;
                VITREO_TRACE("[d3d9] Clear TARGET texRT #%u color=0x%08x "
                             "rt=%ux%u fmt=%u\n",
                             clear_tex_trace, c.color, w, h, fmt);
            }
        }
    }

    [[gnu::always_inline]] void clear() {
        ClearCall c;
        c.rect_count = static_cast<u32>(m.arg(1));
        c.rects = m.arg_ptr(2);
        c.flags = static_cast<u32>(m.arg(3));
        c.color = static_cast<u32>(m.arg(4));

        clear_log_call(c);

        if (!clear_validate(c)) return;
        if (!clear_collect_areas(c)) return;
        clear_resolve_targets(c);
        if (!clear_check_targets(c)) return;
        clear_plan_color(c);
        clear_plan_depth(c);
        mgr.draw_capture_note("C %x %08x %g %x %08x %08x %u %u %u %u %u %d %d\n", c.flags,
                              c.color, static_cast<double>(c.depth_value), c.stencil,
                              state.render_target_surface, state.depth_stencil_surface,
                              static_cast<u32>(c.areas.size()), c.areas[0][0], c.areas[0][1],
                              c.areas[0][2], c.areas[0][3], c.partial ? 1 : 0,
                              c.depth_rects.empty() ? 0 : 1);

        D3d9ClearSnapshot snap{};
        clear_fill_snapshot(c, snap);

        clear_trace_target(c);

        for (u32 slot = 0; slot < state.render_target_surfaces.size(); ++slot) {
            const u32 surface = state.render_target_surfaces[slot];
            if (surface != 0 && surface != state.back_buffer_surface) {
                (void)mgr.add_ref(surface);
                snap.retained.push_back(surface);
            }
        }
        if (state.depth_stencil_surface != 0 &&
            (c.flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) != 0) {
            (void)mgr.add_ref(state.depth_stencil_surface);
            snap.retained.push_back(state.depth_stencil_surface);
        }

        D3d9SubmitQueue::instance().enqueue_clear(std::move(snap));
        m.set_return(D3D_OK);
    }
};

/// IDirect3DDevice9 vtable slots: render-target and depth-stencil binding,
/// BeginScene, EndScene and Clear.
void D3D9Manager::dispatch_device_scene(Marshaler& m, usize slot,
                                        DeviceState& state) {
    SceneDispatch scene{*this, m, state};
    switch (slot) {
    case 37: // SetRenderTarget
        scene.set_render_target();
        return;
    case 38: // GetRenderTarget
        scene.get_render_target();
        return;
    case 39: // SetDepthStencilSurface
        scene.set_depth_stencil_surface();
        return;
    case 40: // GetDepthStencilSurface
        scene.get_depth_stencil_surface();
        return;
    case 41: // BeginScene
        scene.begin_scene();
        return;
    case 42: // EndScene
        scene.end_scene();
        return;
    case 43: // Clear
        scene.clear();
        return;
    }
}

} // namespace vitreo::winapi::d3d9

// SPDX-License-Identifier: LGPL-2.1-only

/// @file gdi32_registration.cpp
/// @brief Export table for gdi32.
///
/// Composition only: maps export names to GdiManager handlers and records each
/// one's stdcall byte count. No drawing behavior lives here -- every handler
/// forwards to the manager or is a small lambda belonging to the export it
/// registers.
///
/// Split out of gdi32.cpp, which was 6,497 lines and 43% registration. The
/// drawing code -- BitBlt, PatBlt, DIB sections, Core Text rendering -- is left
/// where it belongs, and adding an export no longer touches it.
///
/// The export table itself was later split by section: the entries live in
/// the sibling gdi32_*_exports.cpp files, each exposing one
/// add_gdi32_*_exports registrar declared in
/// gdi32_registration_internal.hpp. This file only calls them, in the order
/// the entries were always pushed.
///
/// The export inventory this produces is verified byte-for-byte by
/// tools/architecture/check_export_inventory.sh.

#include "winapi/graphics/gdi32/gdi32.hpp"
#include "winapi/graphics/gdi32/gdi32_registration_internal.hpp"
#include "graphics/contracts/backend_device.hpp"

#include "winapi/core/export_table.hpp"
#include "winapi/core/host_gui_pump.hpp"

#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace vitreo::winapi::inline gdi32 {
#include "random_rgn_contract.inc"

// =============================================================================
// Thunk Registration
// =============================================================================

namespace {

/// The clip exports make_gdi32_exports replaces whole.
bool is_scene_clip_export(const ExportEntry& entry) {
    return entry.name=="SelectClipRgn" || entry.name=="ExtSelectClipRgn" ||
           entry.name=="ExcludeClipRect" || entry.name=="SelectClipPath";
}

/// Every other export that has a handler gets gdi32_locked_and_pumped.
bool takes_gdi_lock_wrapper(const ExportEntry& entry) {
    return !is_scene_clip_export(entry) && static_cast<bool>(entry.handler);
}

void gdi32_locked_and_pumped(void* wctx, HostCall inner, Marshaler& m) {
    auto& mgr = *static_cast<GdiManager*>(wctx);
    {
        GdiManager::ApiLock api_lock(mgr);
        inner(m);
    }
    // Service native presentation during drawing loops that retain a
    // DC and never dispatch messages. This does not pump guest input.
    pump_host_gui();
}

/// What GetRandomRgn captured: the manager by reference and the
/// system-region provider by value (owned through append_rows' shared_ptr).
struct RandomRgnCtx {
    GdiManager& mgr;
    std::function<GdiManager::SystemRegionState()> provider;
};

void gdi32_GetRandomRgn(Marshaler& m, RandomRgnCtx& c) {
            GdiManager::SystemRegionState scene;
            const Handle dc=static_cast<Handle>(m.arg(0));
            if (c.provider && m.arg32(2)==random_rgn_contract::SYSRGN && c.mgr.window_from_dc(dc)!=0) scene=c.provider();
            m.set_return(static_cast<u32>(c.mgr.get_random_region(dc,
                static_cast<Handle>(m.arg(1)),static_cast<i32>(m.arg32(2)),
                m.cpu_is_64bit(),&scene)));
            pump_host_gui();
}

void gdi32_GetMetaRgn(Marshaler& m, GdiManager& mgr) {m.set_return(static_cast<u32>(mgr.get_random_region(
            static_cast<Handle>(m.arg(0)),static_cast<Handle>(m.arg(1)),
            random_rgn_contract::METARGN,m.cpu_is_64bit())));}

void gdi32_SetMetaRgn(Marshaler& m, GdiManager& mgr) {m.set_return(static_cast<u32>(mgr.set_meta_region(
            static_cast<Handle>(m.arg(0)))));}

// Appended after wrap_each, so not wrapped (see make_gdi32_exports).
constexpr ExportRow<RandomRgnCtx> kRandomRgnExports[] = {
    row<RandomRgnCtx, gdi32_GetRandomRgn>("GetRandomRgn", random_rgn_contract::ordinal64, random_rgn_contract::stdcall_bytes, Bits::X64),
    row<RandomRgnCtx, gdi32_GetRandomRgn>("GetRandomRgn", random_rgn_contract::ordinal32, random_rgn_contract::stdcall_bytes, Bits::X86),
};

constexpr ExportRow<GdiManager> kMetaRgnExports[] = {
    row<GdiManager, gdi32_GetMetaRgn>("GetMetaRgn", random_rgn_contract::GetMetaRgn_ordinal64, random_rgn_contract::GetMetaRgn_stdcall_bytes, Bits::X64),
    row<GdiManager, gdi32_GetMetaRgn>("GetMetaRgn", random_rgn_contract::GetMetaRgn_ordinal32, random_rgn_contract::GetMetaRgn_stdcall_bytes, Bits::X86),
    row<GdiManager, gdi32_SetMetaRgn>("SetMetaRgn", random_rgn_contract::SetMetaRgn_ordinal64, random_rgn_contract::SetMetaRgn_stdcall_bytes, Bits::X64),
    row<GdiManager, gdi32_SetMetaRgn>("SetMetaRgn", random_rgn_contract::SetMetaRgn_ordinal32, random_rgn_contract::SetMetaRgn_stdcall_bytes, Bits::X86),
};

}  // namespace

DllExports make_gdi32_exports(
    GdiManager& mgr,
    std::function<std::string()> display_adapter_name_provider, bool guest_is_64bit,
    std::function<GdiManager::SystemRegionState()> system_region_state_provider,
    std::function<u32()> display_settings_generation_provider) {
    DllExports exports;
    if (!display_adapter_name_provider) {
        display_adapter_name_provider = [] {
            const auto* backend = ::vitreo::graphics::active_backend_device();
            return (backend != nullptr && backend->available())
                ? backend->backend_device_name()
                : std::string{};
        };
    }

    // Order is the export-table order (thunk addresses, dump_thunks): do not
    // reorder or regroup these calls.
    add_gdi32_d3dkmt_exports(exports, mgr, std::move(display_adapter_name_provider));
    add_gdi32_dc_object_exports(exports, mgr);
    add_gdi32_drawing_exports(exports, mgr);
    add_gdi32_dc_state_palette_exports(exports, mgr);
    add_gdi32_viewport_region_exports(exports, mgr);
    add_gdi32_shape_region_exports(exports, mgr);
    add_gdi32_dc_attribute_exports(exports, mgr);
    add_gdi32_metafile_text_query_exports(exports, mgr);
    add_gdi32_text_font_exports(exports, mgr);
    add_gdi32_char_placement_exports(exports, mgr);
    add_gdi32_path_print_exports(exports, mgr,guest_is_64bit);

    // The clip exports are replaced whole (they need the window's system
    // region before the GDI lock); every other export that has a handler
    // runs under the GDI lock and pumps the host GUI afterwards
    // (gdi32_locked_and_pumped, whether the entry is a table row or a lambda).
    for (auto& entry : exports.entries) {
        if (is_scene_clip_export(entry)) {
            const auto name=entry.name;
            entry.handler=[&mgr,name,provider=system_region_state_provider](Marshaler& m) {
                const Handle dc=static_cast<Handle>(m.arg(0));GdiManager::SystemRegionState scene;
                if(provider && mgr.window_from_dc(dc)!=0)scene=provider();
                i32 result=0;
                if(name=="SelectClipRgn")result=mgr.select_clip_rgn(dc,static_cast<Handle>(m.arg(1)),&scene);
                else if(name=="ExtSelectClipRgn")result=mgr.ext_select_clip_rgn(dc,static_cast<Handle>(m.arg(1)),static_cast<i32>(m.arg32(2)),&scene);
                else if(name=="ExcludeClipRect")result=mgr.exclude_clip_rect(dc,static_cast<i32>(m.arg32(1)),static_cast<i32>(m.arg32(2)),static_cast<i32>(m.arg32(3)),static_cast<i32>(m.arg32(4)),&scene);
                else result=mgr.select_clip_path(dc,static_cast<i32>(m.arg32(1)),&scene)?1:0;
                m.set_return(static_cast<u32>(result));pump_host_gui();
            };
        }
    }
    wrap_each(exports, &gdi32_locked_and_pumped, &mgr, &takes_gdi_lock_wrapper);
    // Shape snapshots must precede the GDI lock: USER32 never holds its state
    // lock across a GDI call. This method owns its own GDI API lock.
    append_rows(exports, kRandomRgnExports,
                std::make_shared<RandomRgnCtx>(
                    RandomRgnCtx{mgr, std::move(system_region_state_provider)}),
                guest_is_64bit);
    append_rows(exports, kMetaRgnExports, mgr, guest_is_64bit);
    if (display_settings_generation_provider) {
        // DdQueryDisplaySettingsUniqueness is the header alias. Windows
        // exports GdiEntry13 at the same ordinal on x86 and x64.
        exports.entries.push_back({"GdiEntry13", 1555,
            [provider = std::move(display_settings_generation_provider)](Marshaler& m) {
                m.set_return(provider());
            }, 0});
    }
    return exports;
}

}  // namespace vitreo::winapi::gdi32

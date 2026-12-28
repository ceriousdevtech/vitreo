// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// DLL registry part: propsys, comctl32, riched20, uxtheme, dwmapi, Media Foundation and dcomp

#include "dll_registry.hpp"
#include "dll_registry_internal.hpp"

#include "app/cli/app_cli_switches.hpp"

#include "ipc/hwnd_registry.hpp"
#include "windowing/cocoa/cocoa_bridge.hpp"
#include "winapi/com/propsys/propsys.hpp"
#include "winapi/graphics/dcomp/dcomp.hpp"
#include "winapi/graphics/dwmapi/dwmapi.hpp"
#include "winapi/user32/windows/nc_metrics.hpp"
#include "winapi/media/mf_modules.hpp"
#include "winapi/media/mfplat/mfplat.hpp"
#include "winapi/media/mfplay/mfplay.hpp"
#include "winapi/graphics/gdiplus/gdiplus.hpp"
#include "winapi/ui/msctf/msctf.hpp"
#include "winapi/ui/msctf/tsf.hpp"
#include "winapi/ui/uxtheme/uxtheme.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/ui/riched20/riched20.hpp"
#include "winapi/ui/msftedit/msftedit.hpp"
#include "winapi/user32/classes/window_class.hpp"

#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <string>

namespace vitreo::cli {

bool ws8_enabled_from_environment() {
    return switches::app_cli::ws8.read_now();
}

void register_ui_controls_dlls(RuntimeContext& ctx, bool guest_is_64bit) {
    auto& reg = ctx.thunk_registry;

    // -- propsys.dll --
    {
        auto propsys_exports = winapi::make_propsys_exports(ctx.com_mgr, ctx.com_task_memory_mgr);
        {
            // Audit completions. The property system is not modelled; each entry nulls its out parameter and reports E_NOTIMPL rather than an empty store.
            winapi::DllExports audit;
            audit.entries.push_back({"PSCreateMemoryPropertyStore", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg(0);
                    if (const GuestAddr o = m.arg_ptr(1); o != 0) (void)m.write_ptr(o, 0);
                    m.set_return(0x80004001u);
                }, 8});
            audit.entries.push_back({"InitPropVariantFromCLSID", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg_ptr(0);
                    const GuestAddr out = m.arg_ptr(1);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    // A PROPVARIANT holding a CLSID needs an allocated copy of
                    // the GUID; without CoTaskMemAlloc ownership modelled here
                    // the correct answer is a cleared VT_EMPTY and a failure.
                    (void)m.write_u16(out, 0);
                    m.set_return(0x80004001u);
                }, 8});
            // HRESULT PropVariantToBSTR(REFPROPVARIANT, BSTR*)
            audit.entries.push_back({"PropVariantToBSTR", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg_ptr(0);
                    const GuestAddr out = m.arg_ptr(1);
                    if (out == 0) { m.set_return(0x80070057u); return; }
                    // A BSTR result needs SysAllocString ownership over a
                    // converted PROPVARIANT. The store is not modelled, so
                    // null the out parameter and report it rather than hand
                    // back a pointer the caller would SysFreeString.
                    (void)m.write_ptr(out, 0);
                    m.set_return(0x80004001u);
                }, 8});
            audit.entries.push_back({"VariantCompare", 0,
                [](winapi::Marshaler& m) {
                    (void)m.arg_ptr(0);
                    (void)m.arg_ptr(1);
                    // Ordering needs full VARIANT coercion; 0 would claim the
                    // two are equal, so report the comparison as unavailable.
                    m.set_return(0x80004001u);
                }, 8});
            merge_exports(propsys_exports, std::move(audit));
        }
        (void)reg.register_dll("propsys.dll", std::move(propsys_exports));
    }

    // -- comctl32.dll --
    {
        // Property sheets call user32 / kernel32 / gdi32 through their exports.
        ctx.comctl32_mgr.set_thunk_registry(&ctx.thunk_registry);
        auto comctl_exports = winapi::create_comctl32_thunks(ctx.comctl32_mgr,
            [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_TrackMouseEvent(m); },
            [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_SetScrollInfo(m); },
            winapi::FlatScrollHandlers{
                [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_GetScrollPos(m); },
                [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_SetScrollPos(m); },
                [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_GetScrollInfo(m); },
                [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_GetScrollRange(m); },
                [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_SetScrollRange(m); },
                [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_EnableScrollBar(m); },
                [&ctx](winapi::Marshaler& m) { ctx.u32_ext_mgr.impl_ShowScrollBar(m); }});
        (void)reg.register_dll("comctl32.dll", std::move(comctl_exports));

        ctx.gdiplus_mgr.set_thunk_registry(&ctx.thunk_registry);
        ctx.gdiplus_mgr.set_vfs(&ctx.vfs);
        ctx.gdiplus_mgr.set_gdi_manager(&ctx.gdi_mgr);
        ctx.gdiplus_mgr.set_resource_manager(&ctx.resource_mgr);
        auto gdip_exports = winapi::create_gdiplus_thunks(ctx.gdiplus_mgr, guest_is_64bit);
        (void)reg.register_dll("gdiplus.dll", std::move(gdip_exports));
    }

    // -- riched20.dll / riched32.dll: loading them registers RichEdit20W /
    // RichEdit20A and RICHEDIT, whose windows are user32's rich edit control
    // (richedit_classes_probe); the last FreeLibrary removes the classes.
    {
        winapi::RichEditModuleServices services;
        services.control_proc = [&ctx](winapi::Marshaler& m, std::wstring_view base, bool ansi) {
            ctx.u32_ext_mgr.module_class_proc(m, base, ansi);
        };
        services.export_address = [&ctx](const char* dll, const char* name) -> GuestAddr {
            auto thunk = ctx.thunk_registry.get_thunk_address(dll, name);
            return thunk.is_ok() ? ctx.thunk_registry.guest_entry(thunk.value()) : 0;
        };
        services.register_class = [&ctx, guest_is_64bit](std::wstring_view name, bool unicode, GuestAddr base,
                                                         GuestAddr wndproc) {
            winapi::set_module_native_class(name, wndproc);
            winapi::WindowClassData cls;
            cls.class_name = std::wstring(name);
            cls.style = winapi::kRichEditClassStyle;
            cls.wndproc = wndproc;
            cls.wnd_extra = guest_is_64bit ? 8 : 4;  // one pointer
            cls.hinstance = base;
            cls.hbr_background = winapi::kRichEditClassBrush;
            cls.unicode = unicode;
            winapi::ClassError error = winapi::ClassError::None;
            if (ctx.wclass_mgr.register_class(cls, error) == 0) {
                std::fprintf(stderr, "[vitreo] riched20: %ls registration failed (%u)\n",
                             cls.class_name.c_str(), static_cast<unsigned>(error));
            }
        };
        services.unregister_class = [&ctx](std::wstring_view name, GuestAddr base) {
            winapi::ClassError error = winapi::ClassError::None;
            if (!ctx.wclass_mgr.unregister_class(std::wstring(name), base, error)) return false;
            winapi::clear_module_native_class(name);
            return true;
        };
        services.publish_interface_ids = [&ctx](const char* dll) {
            // riched20 exports the first five interface identifiers of the
            // msftedit set, at the same ordinals (2, 3, 5, 6, 7).
            static std::atomic<bool> published{false};
            if (published.exchange(true)) return;
            std::vector<winapi::MsfteditInterfaceId> ids;
            for (const auto& id : winapi::msftedit_interface_ids())
                if (id.ordinal <= 7) ids.push_back(id);
            const u64 block = ctx.vmm.virtual_alloc(0, ids.size() * 16, 0x3000, 0x04);
            if (block == 0) {
                std::fprintf(stderr, "[vitreo] riched20: cannot allocate the IID_* data exports\n");
                return;
            }
            for (usize i = 0; i < ids.size(); ++i) {
                const GuestAddr at = static_cast<GuestAddr>(block + i * 16);
                (void)ctx.u32_ext_mgr.memory().write_bytes(at, reinterpret_cast<const Byte*>(ids[i].guid.data()), 16);
                ctx.thunk_registry.register_data_export(dll, ids[i].name, at, ids[i].ordinal);
            }
            u32 old_protect = 0;
            (void)ctx.vmm.virtual_protect(block, ids.size() * 16, 0x02, &old_protect);
        };
        (void)reg.register_dll("riched20.dll", winapi::create_riched20_thunks(guest_is_64bit, services));
        (void)reg.register_dll("riched32.dll", winapi::create_riched32_thunks(services));
    }
    // -- Msftedit.dll (Rich Edit 4.1+): loading registers RICHEDIT50W, whose
    // windows are the native Rich Edit control; the last FreeLibrary removes
    // the class and the module (msftedit_lifecycle_probe).
    {
        winapi::MsfteditServices services;
        services.control_proc = [&ctx](winapi::Marshaler& m, bool ansi) {
            ctx.u32_ext_mgr.module_class_proc(m, L"RICHEDIT50W", ansi);
        };
        services.export_address = [&ctx](const char* name) -> GuestAddr {
            auto thunk = ctx.thunk_registry.get_thunk_address("msftedit.dll", name);
            return thunk.is_ok() ? ctx.thunk_registry.guest_entry(thunk.value()) : 0;
        };
        services.register_class = [&ctx, guest_is_64bit](GuestAddr base, GuestAddr wndproc) {
            // The IID_* data exports, published at the first load: their
            // addresses then stay the same across unload and reload.
            static std::atomic<bool> iids_published{false};
            if (!iids_published.exchange(true)) {
                const auto ids = winapi::msftedit_interface_ids();
                const u64 block = ctx.vmm.virtual_alloc(0, ids.size() * 16,
                                                        0x3000 /*MEM_COMMIT|MEM_RESERVE*/,
                                                        0x04 /*PAGE_READWRITE*/);
                if (block != 0) {
                    for (usize i = 0; i < ids.size(); ++i) {
                        const GuestAddr at = static_cast<GuestAddr>(block + i * 16);
                        (void)ctx.u32_ext_mgr.memory().write_bytes(
                            at, reinterpret_cast<const Byte*>(ids[i].guid.data()), 16);
                        ctx.thunk_registry.register_data_export(
                            "msftedit.dll", ids[i].name, at, ids[i].ordinal);
                    }
                    u32 old_protect = 0;
                    (void)ctx.vmm.virtual_protect(block, ids.size() * 16, 0x02 /*PAGE_READONLY*/,
                                                  &old_protect);
                } else {
                    std::fprintf(stderr, "[msftedit] cannot allocate the IID_* data exports\n");
                }
            }
            winapi::set_module_native_class(L"RICHEDIT50W", wndproc);
            winapi::WindowClassData cls;
            cls.class_name = L"RICHEDIT50W";
            cls.style = winapi::kMsfteditClassStyle;
            cls.wndproc = wndproc;
            cls.wnd_extra = guest_is_64bit ? 8 : 4;  // one pointer
            cls.hinstance = base;
            cls.hbr_background = winapi::kMsfteditClassBrush;
            cls.unicode = true;
            winapi::ClassError error = winapi::ClassError::None;
            if (ctx.wclass_mgr.register_class(cls, error) == 0) {
                std::fprintf(stderr, "[msftedit] RICHEDIT50W registration failed (%u)\n",
                             static_cast<unsigned>(error));
            }
        };
        services.unregister_class = [&ctx](GuestAddr base) {
            winapi::ClassError error = winapi::ClassError::None;
            // A class with live windows stays registered (UnregisterClass:
            // ERROR_CLASS_HAS_WINDOWS), and so do its native windows.
            if (ctx.wclass_mgr.unregister_class(L"RICHEDIT50W", base, error)) {
                winapi::clear_module_native_class(L"RICHEDIT50W");
            }
        };
        (void)reg.register_dll("msftedit.dll",
                               winapi::create_msftedit_thunks(guest_is_64bit, std::move(services)));
    }
    // -- uxtheme.dll: Aero's metrics, macOS artwork (AppKit palette) --
    {
        winapi::UxThemeServices ux;
        ux.hwnd_mgr = &ctx.hwnd_mgr;
        ux.gdi = &ctx.gdi_mgr;
        ux.host = &ctx.cocoa_bridge;
        ux.send_message = [&ctx](u32 hwnd, u32 msg, u64 wparam, u64 lparam) {
            return ctx.msgsend_mgr.send_message(static_cast<windowing::HWND>(hwnd), msg, wparam, lparam);
        };
        ux.system_metric = [&ctx](i32 index) {
            bool valid = false;
            return ctx.u32_ext_mgr.system_metric(index, 0, valid);
        };
        ux.parent = [&ctx](u32 hwnd) -> u32 {
            constexpr u32 WS_CHILD = 0x40000000u;
            const auto* win = ctx.hwnd_mgr.find(static_cast<windowing::HWND>(hwnd));
            if (win == nullptr || (win->style & WS_CHILD) == 0) return 0;
            return static_cast<u32>(win->parent);
        };
        ux.map_point = [&ctx](u32 from, u32 to, i32& x, i32& y) {
            const auto a = winapi::client_origin_to_desktop(ctx.hwnd_mgr, static_cast<windowing::HWND>(from));
            const auto b = winapi::client_origin_to_desktop(ctx.hwnd_mgr, static_cast<windowing::HWND>(to));
            x += a.x - b.x;
            y += a.y - b.y;
            return true;
        };
        ux.apps_use_light_theme = [&ctx]() -> std::optional<u32> {
            auto key = ctx.registry.open_key(
                capsule::HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", false,
                capsule::RegView::Native64);
            if (key.is_err()) return std::nullopt;
            auto value = ctx.registry.query_value(key.value(), L"AppsUseLightTheme");
            ctx.registry.close_key(key.value());
            if (value.is_err()) return std::nullopt;
            const auto* dword = std::get_if<u32>(&value.value().data);
            if (value.value().type != capsule::RegType::Dword || dword == nullptr) return std::nullopt;
            return *dword;
        };
        auto ux_exports = winapi::create_uxtheme_thunks(ux);
        (void)reg.register_dll("uxtheme.dll", std::move(ux_exports));
    }

    // -- msctf.dll (Learn: inputscope.h, SetInputScope and siblings) --
    {
        auto msctf_exports = winapi::create_msctf_thunks(&ctx.hwnd_mgr, &ctx.com_mgr);
        (void)reg.register_dll("msctf.dll", std::move(msctf_exports));
        ctx.u32_ext_mgr.set_focus_observer(
            [&ctx, guest_is_64bit](windowing::HWND hwnd, bool gained, windowing::HWND other) {
                const auto tsf = winapi::tsf_of(ctx.com_mgr);
                if (!winapi::tsf_thread_has_manager(*tsf)) return;
                cpu::CpuState cpu{};
                if (guest_is_64bit) cpu.init_long_mode();
                else cpu.init_protected_mode();
                winapi::Marshaler m(ctx.u32_ext_mgr.memory());
                m.attach_cpu(cpu);
                winapi::tsf_window_focus_changed(*tsf, m, hwnd, gained, other);
            });
    }

    // -- dwmapi.dll --
    {
        auto dwm_exports = winapi::create_dwmapi_thunks(
            [&ctx](u32 hwnd, bool client_drawn) {
                if (auto* win = ctx.hwnd_mgr.find(
                        static_cast<windowing::HWND>(hwnd))) {
                    win->client_drawn_frame = client_drawn;
                    if (client_drawn) {
                        win->client_offset = {};
                    }
                }
                if (ctx.cocoa_bridge.has_native_window(
                        static_cast<windowing::HWND>(hwnd))) {
                    ctx.cocoa_bridge.set_client_drawn_frame(
                        static_cast<windowing::HWND>(hwnd), client_drawn);
                }
            }, ctx.cocoa_bridge.get_primary_monitor_info().refresh_rate_hz,
            winapi::DwmWindowServices{
                [&ctx](u32 hwnd) {
                    const auto* win = ctx.hwnd_mgr.find(
                        static_cast<windowing::HWND>(hwnd));
                    constexpr u32 WS_CHILD = 0x40000000u;
                    // DWM answers for every window of the desktop.
                    const auto peer = win == nullptr ? ipc::hwnd_registry_attributes(hwnd)
                                                     : std::nullopt;
                    if (win == nullptr && !peer) return winapi::DwmWindowKind::Invalid;
                    return ((win != nullptr ? win->style : peer->style) & WS_CHILD) != 0
                        ? winapi::DwmWindowKind::Child
                        : winapi::DwmWindowKind::TopLevel;
                },
                [&ctx](u64 hrgn) {
                    winapi::ClipRect rect{};
                    return ctx.gdi_mgr.get_region_rect(
                        static_cast<winapi::Handle>(hrgn), rect);
                },
                // DWMWA_EXTENDED_FRAME_BOUNDS, measured (s1win_dwm_probe):
                // the window rect without the invisible part of the frame
                // (frame thickness - 1 on the left, right and bottom; the top
                // edge is visible); a maximized window loses the whole frame
                // on every side, a minimized one only on the left and right.
                [&ctx](u32 hwnd, i32* rect) {
                    const auto* win = ctx.hwnd_mgr.find(
                        static_cast<windowing::HWND>(hwnd));
                    if (win == nullptr) {
                        const auto peer = ipc::hwnd_registry_attributes(hwnd);
                        if (!peer) return false;
                        const i32 pf = winapi::nc_metrics::frame_thickness(peer->style, 0);
                        const bool max = (peer->style & windowing::WS::MAXIMIZE) != 0;
                        const i32 cut = max ? pf : pf > 0 ? pf - 1 : 0;
                        rect[0] = peer->left + cut;
                        rect[1] = peer->top + (max ? pf : 0);
                        rect[2] = peer->right - cut;
                        rect[3] = peer->bottom - cut;
                        return true;
                    }
                    const i32 f = winapi::nc_metrics::frame_thickness(win->style, 0);
                    const i32 inv = f > 0 ? f - 1 : 0;
                    rect[0] = win->rect.left;
                    rect[1] = win->rect.top;
                    rect[2] = win->rect.right;
                    rect[3] = win->rect.bottom;
                    if (win->maximized) {
                        rect[0] += f; rect[1] += f; rect[2] -= f; rect[3] -= f;
                    } else if (win->minimized) {
                        rect[0] += inv; rect[2] -= inv;
                    } else {
                        rect[0] += inv; rect[2] -= inv; rect[3] -= inv;
                    }
                    return true;
                },
                [&ctx](u32 hwnd) {
                    const auto* win = ctx.hwnd_mgr.find(
                        static_cast<windowing::HWND>(hwnd));
                    if (win == nullptr) return false;
                    constexpr u32 kCaption = 0x00C00000u, kDlgFrame = 0x00400000u,
                                  kThickFrame = 0x00040000u;
                    return (win->style & kCaption) == kCaption ||
                           (win->style & (kDlgFrame | kThickFrame)) != 0;
                },
                // DwmSetIconicThumbnail / LivePreviewBitmap: the bitmap's shape.
                [&ctx](u64 hbitmap, winapi::DwmBitmapInfo& info) {
                    constexpr u32 kObjBitmap = 7;  // OBJ_BITMAP (wingdi.h)
                    const auto h = static_cast<winapi::Handle>(hbitmap);
                    if (ctx.gdi_mgr.object_type(h) != kObjBitmap) return false;
                    winapi::GdiManager::BitmapRgbaCopy copy;
                    if (!ctx.gdi_mgr.copy_bitmap_rgba(h, copy)) return false;
                    info.dib_section = copy.from_dib;
                    info.bits_per_pixel = copy.bpp;
                    info.width = copy.width;
                    info.height = copy.height;
                    return true;
                },
                [&ctx](u32 hwnd, i32& width, i32& height) {
                    const auto* win = ctx.hwnd_mgr.find(
                        static_cast<windowing::HWND>(hwnd));
                    if (win == nullptr) return false;
                    width = win->rect.right - win->rect.left;
                    height = win->rect.bottom - win->rect.top;
                    return true;
                }});
        (void)reg.register_dll("dwmapi.dll", std::move(dwm_exports));
    }
}

void register_media_foundation_dcomp_dlls(RuntimeContext& ctx) {
    auto& reg = ctx.thunk_registry;

    // -- Media Foundation: mfplat / mf / mfreadwrite / evr / msmpeg2vdec / dxva2 --
    // One consistent model (Learn "Media Feature Pack"): every DLL of the
    // pack exists, the platform starts up, attribute and media-type objects
    // are real, and nothing that needs a pipeline (transforms, sources,
    // sinks, renderers, decoders) exists -- enumerations are empty and every
    // factory fails loudly with its documented HRESULT. A Windows where
    // mfplat loads but evr/msmpeg2vdec do not is a state no edition has.
    {
        ctx.mfplat_mgr.set_thunk_registry(&ctx.thunk_registry);
        const GuestAddr mf_scratch = reserve_scratch_region(
            ctx.vmm, "mfplat COM",
            winapi::MfPlatManager::MFPLAT_SCRATCH_BASE,
            winapi::MfPlatManager::MFPLAT_SCRATCH_SIZE);
        if (mf_scratch != 0) ctx.mfplat_mgr.set_scratch_base(mf_scratch);
        // Buffers handed to the guest (GetItem, GetAllocated*) are freed by
        // PropVariantClear / CoTaskMemFree, so they come from ole32's task
        // allocator; stored IUnknowns are AddRef'd/Released/queried through
        // the guest's own vtables.
        ctx.mfplat_mgr.set_task_allocator(
            [&com = ctx.com_mgr](u64 size) -> GuestAddr {
                return com.co_task_mem_alloc_guest(size);
            },
            [&com = ctx.com_mgr](GuestAddr address) {
                com.co_task_mem_free_guest(address);
            });
        ctx.mfplat_mgr.set_guest_vtable_call(
            [&com = ctx.com_mgr](winapi::Marshaler& m, GuestAddr punk, u32 slot,
                                 const u64* args, usize count) -> u32 {
                return com.call_guest_slot(m, punk, slot, args, count);
            });
        // The gate: with VITREO_WS8 unset (or any value but "0") every Media
        // Foundation module is registered with its whole contract
        // (mfplat, mf with the Media Session, mfreadwrite, evr, dxva2
        // and the in-process codec / converter servers); VITREO_WS8=0
        // registers the tables without it (no mf.dll: callers that need
        // shlwapi/mf/mfplat/mfplay together then leave Media Foundation
        // alone). Read once here; install_mfplat_services runs the matching
        // per-process bring-up.
        ctx.media_foundation_enabled = ws8_enabled_from_environment();
        for (auto& mod : winapi::create_media_foundation_modules(ctx.mfplat_mgr, ctx.media_foundation_enabled))
            (void)reg.register_dll(mod.dll, std::move(mod.exports));
    }

    // -- mfplay.dll: the Media Foundation simple player, on the host media
    // backend. Its guest-call, window and presentation hooks are installed
    // with the run loop (install_media_callbacks).
    {
        ctx.mfplay_mgr.set_thunk_registry(&ctx.thunk_registry);
        (void)reg.register_dll("mfplay.dll", winapi::create_mfplay_thunks(ctx.mfplay_mgr));
    }

    // -- dcomp.dll --
    {
        auto dcomp_exports = winapi::create_dcomp_thunks(ctx.dcomp_mgr);
        (void)reg.register_dll("dcomp.dll", std::move(dcomp_exports));
        winapi::DcompManager::MethodThunks methods{};
        const auto thunk = [&](const std::string& name) {
            const auto address = reg.get_thunk_address("dcomp.dll", name);
            return address.is_ok() ? address.value() : GuestAddr{0};
        };
        for (usize slot = 0; slot < winapi::dcomp::DEVICE_METHOD_COUNT;
             ++slot) {
            methods.device[slot] = thunk(
                winapi::dcomp_device_method_export_name(slot));
        }
        for (usize slot = 0; slot < winapi::dcomp::DEVICE2_METHOD_COUNT;
             ++slot) {
            methods.device2[slot] = thunk(
                winapi::dcomp_device2_method_export_name(slot));
        }
        for (usize slot = 0;
             slot < winapi::dcomp::DESKTOP_DEVICE_METHOD_COUNT; ++slot) {
            methods.desktop_device[slot] = thunk(
                winapi::dcomp_desktop_method_export_name(slot));
        }
        for (usize slot = 0; slot < winapi::dcomp::DEVICE3_METHOD_COUNT;
             ++slot) {
            methods.device3[slot] = thunk(
                winapi::dcomp_device3_method_export_name(slot));
        }
        for (usize slot = 0; slot < winapi::dcomp::TARGET_METHOD_COUNT;
             ++slot) {
            methods.target[slot] = thunk(
                winapi::dcomp_target_method_export_name(slot));
        }
        for (usize slot = 0; slot < winapi::dcomp::VISUAL2_METHOD_COUNT;
             ++slot) {
            methods.visual2[slot] = thunk(
                winapi::dcomp_visual_method_export_name(slot));
        }
        for (usize slot = 0;
             slot < winapi::dcomp::TRANSLATE_TRANSFORM_METHOD_COUNT; ++slot) {
            methods.translate_transform[slot] = thunk(
                winapi::dcomp_translate_transform_method_export_name(slot));
        }
        for (usize slot = 0;
             slot < winapi::dcomp::SCALE_TRANSFORM_METHOD_COUNT; ++slot) {
            methods.scale_transform[slot] = thunk(
                winapi::dcomp_scale_transform_method_export_name(slot));
        }
        for (usize slot = 0;
             slot < winapi::dcomp::ROTATE_TRANSFORM_METHOD_COUNT; ++slot) {
            methods.rotate_transform[slot] = thunk(
                winapi::dcomp_rotate_transform_method_export_name(slot));
        }
        for (usize slot = 0;
             slot < winapi::dcomp::SKEW_TRANSFORM_METHOD_COUNT; ++slot) {
            methods.skew_transform[slot] = thunk(
                winapi::dcomp_skew_transform_method_export_name(slot));
        }
        for (usize slot = 0;
             slot < winapi::dcomp::MATRIX_TRANSFORM_METHOD_COUNT; ++slot) {
            methods.matrix_transform[slot] = thunk(
                winapi::dcomp_matrix_transform_method_export_name(slot));
        }
        for (usize slot = 0;
             slot < winapi::dcomp::RECTANGLE_CLIP_METHOD_COUNT; ++slot) {
            methods.rectangle_clip[slot] = thunk(
                winapi::dcomp_rectangle_clip_method_export_name(slot));
        }
        for (usize slot = 0; slot < winapi::dcomp::SURFACE_METHOD_COUNT;
             ++slot) {
            methods.surface[slot] = thunk(
                winapi::dcomp_surface_method_export_name(slot));
        }
        for (usize slot = 0; slot < winapi::dcomp::UPDATE_OBJECT_METHOD_COUNT;
             ++slot) {
            methods.update_object[slot] = thunk(
                winapi::dcomp_update_object_method_export_name(slot));
        }
        ctx.dcomp_mgr.set_method_thunks(std::move(methods));
    }
}

} // namespace vitreo::cli

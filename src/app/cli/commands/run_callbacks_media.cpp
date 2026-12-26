// SPDX-License-Identifier: LGPL-2.1-only
// Vitreo - Windows Runtime Engine for macOS ARM64
// CLI-002: guest-call boundaries for multimedia timers, waveOut and FLS cleanup

#include "run_internal.hpp"
#include "core/base/diag_switches.hpp"
#include "runtime/process/runtime_context.hpp"
#include "runtime/execution/guest_run_loop.hpp"
#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"
#include "ipc/hwnd_registry.hpp"
#include "winapi/graphics/common/gpu_event_signaler.hpp"
#include "audio/contracts/media_player.hpp"
#include "winapi/media/mfplay/mfplay.hpp"
#include "winapi/media/mf_bring_up.hpp"
#include "winapi/media/mfplat/mf_attributes.hpp"
#include "winapi/media/mfplat/mf_combase_strings.hpp"
#include "winapi/media/mfplat/mf_media_properties.hpp"
#include "winapi/media/mfplat/mf_file_io.hpp"
#include "winapi/media/mfplat/mf_registry_access.hpp"
#include "winapi/graphics/d3d11/d3d11_media_bridge.hpp"
#include <vitreo/virtual_tsc.hpp>
#include <vitreo/diagnostics.hpp>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include <optional>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::cli {

namespace {

/// mfplay.dll (MfPlayManager) host hooks: guest calls on the calling thread
/// and on a Vitreo service thread (MFP_OPTION_FREE_THREADED_CALLBACK), the
/// player's hidden event window through user32's own exports, message
/// posting, Windows path resolution, the host media backend and video
/// presentation into the hWnd.
void install_mfplay_hooks(cpu::CpuState& cpu, GuestMemory& memory,
                          RuntimeContext& ctx, bool is_64bit, u64 peb_address) {
    ctx.mfplay_mgr.set_memory(&memory);
    winapi::MfPlayManager::Host host;
    const auto call_guest = [&cpu, &memory, &ctx, is_64bit](
                                GuestAddr function, const u64* args,
                                usize count) -> u64 {
        return run_guest_callback(active_guest_cpu_or(cpu), memory,
                                  ctx.thunk_registry, ctx.process_mgr,
                                  function, args, count, is_64bit);
    };
    host.call_guest = call_guest;
    host.call_guest_service =
        [&memory, &ctx, is_64bit, peb_address](GuestAddr function, const u64* args,
                           usize count) -> u64 {
            // The free-threaded callback thread is a real thread of its own
            // to the guest, with a persistent stack and TEB (as waveOut's).
            constexpr u32 MFPLAY_SERVICE_TID = 0xF0000003u;
            static thread_local bool initialised = false;
            static thread_local GuestThreadContext gtc{};
            if (!initialised) {
                initialised = true;
                winapi::ThreadManager::set_current_thread_id(MFPLAY_SERVICE_TID);
                ctx.thread_mgr.add_service_thread(MFPLAY_SERVICE_TID);
                init_thread_jit_state(memory);
                GuestThreadContextParams params{};
                params.is_64bit = is_64bit;
                params.peb_address = peb_address;
                gtc = create_guest_thread_context(memory, ctx, params,
                                                  MFPLAY_SERVICE_TID);
            }
            if (!gtc.valid()) return 0;
            cpu::CpuState service_cpu = make_guest_cpu_state(memory, gtc, is_64bit);
            return run_guest_callback(service_cpu, memory, ctx.thunk_registry,
                                      ctx.process_mgr, function, args, count,
                                      is_64bit);
        };
    const auto user32 = [&ctx](const char* name) -> GuestAddr {
        auto address = ctx.thunk_registry.get_thunk_address("user32.dll", name);
        return address.is_ok() ? address.value() : GuestAddr{0};
    };
    host.create_event_window = [call_guest, user32, &ctx, &memory, is_64bit](
                                   GuestAddr wndproc) -> u64 {
        static std::mutex mutex;
        static GuestAddr scratch = 0;
        std::lock_guard<std::mutex> lock(mutex);
        constexpr u32 kCommitReserve = 0x3000;  // MEM_COMMIT | MEM_RESERVE
        constexpr u32 kReadWrite = 0x04;        // PAGE_READWRITE
        if (scratch == 0) {
            scratch = static_cast<GuestAddr>(
                ctx.vmm.virtual_alloc(0, 0x1000, kCommitReserve, kReadWrite));
            if (scratch == 0) return 0;
            // RegisterClassExW(WNDCLASSEXW) once per process: cbSize, style,
            // lpfnWndProc, cbClsExtra, cbWndExtra, hInstance, hIcon, hCursor,
            // hbrBackground, lpszMenuName, lpszClassName, hIconSm.
            const char16_t name[] = u"VitreoMFPlayEventWindow";
            const GuestAddr class_name = scratch + 0x100;
            for (usize i = 0; i < sizeof(name) / sizeof(name[0]); ++i) {
                (void)memory.write_u16(class_name + i * 2, static_cast<u16>(name[i]));
            }
            const u32 ptr = is_64bit ? 8u : 4u;
            const u32 size = is_64bit ? 80u : 48u;
            const GuestAddr wc = scratch;
            const auto put_ptr = [&](GuestAddr at, u64 v) {
                if (is_64bit) (void)memory.write_u64(at, v);
                else (void)memory.write_u32(at, static_cast<u32>(v));
            };
            (void)memory.write_u32(wc, size);
            (void)memory.write_u32(wc + 4, 0);
            put_ptr(wc + 8, wndproc);
            const GuestAddr after_proc = wc + 8 + ptr;
            (void)memory.write_u32(after_proc, 0);
            (void)memory.write_u32(after_proc + 4, 0);
            for (u32 i = 0; i < 6; ++i) put_ptr(after_proc + 8 + i * ptr, 0);
            put_ptr(after_proc + 8 + 5 * ptr, class_name);  // lpszClassName
            put_ptr(after_proc + 8 + 6 * ptr, 0);           // hIconSm
            const u64 args[1] = {wc};
            if (call_guest(user32("RegisterClassExW"), args, 1) == 0) {
                scratch = 0;
                return 0;
            }
        }
        // A message-only window (parent HWND_MESSAGE) owned by this thread.
        const u64 hwnd_message = is_64bit ? ~u64{2} : u64{0xFFFFFFFDu};
        const u64 args[12] = {0, scratch + 0x100, 0, 0, 0, 0, 0, 0,
                              hwnd_message, 0, 0, 0};
        return call_guest(user32("CreateWindowExW"), args, 12);
    };
    host.destroy_window = [call_guest, user32](u64 hwnd) {
        const u64 args[1] = {hwnd};
        (void)call_guest(user32("DestroyWindow"), args, 1);
    };
    host.def_window_proc = [call_guest, user32](u64 hwnd, u32 msg, u64 wparam,
                                                u64 lparam) -> u64 {
        const u64 args[4] = {hwnd, msg, wparam, lparam};
        return call_guest(user32("DefWindowProcW"), args, 4);
    };
    host.post_message = [&ctx](u64 hwnd, u32 msg, u64 wparam, u64 lparam) {
        return ctx.msgsend_mgr.post_message(static_cast<windowing::HWND>(hwnd),
                                            msg, wparam, lparam);
    };
    host.current_thread_id = [] {
        return winapi::ThreadManager::get_current_thread_id_static();
    };
    host.resolve_path = [&ctx](const std::string& path) -> std::optional<std::string> {
        auto resolved = ctx.vfs.resolve_host_path(path);
        if (resolved.is_err()) return std::nullopt;
        return resolved.value();
    };
    host.create_media = [] { return audio::create_media_player(); };
    host.present_video = [&ctx](u64 hwnd, const u8* rgba, i32 width, i32 height) {
        ctx.cocoa_bridge.present_video_overlay(static_cast<windowing::HWND>(hwnd),
                                               rgba, width, height);
    };
    host.hide_video = [&ctx](u64 hwnd) {
        ctx.cocoa_bridge.hide_video_overlay(static_cast<windowing::HWND>(hwnd));
    };
    host.client_size = [&ctx](u64 hwnd, i32& width, i32& height) {
        const auto rect = ctx.hwnd_mgr.client_rect(static_cast<windowing::HWND>(hwnd));
        if (!rect) return false;
        width = rect->width();
        height = rect->height();
        return true;
    };
    host.alloc_guest = [&ctx](u64 size) -> GuestAddr {
        return static_cast<GuestAddr>(ctx.vmm.virtual_alloc(0, size, 0x3000, 0x04));
    };
    host.task_alloc = [&ctx](u64 size) -> GuestAddr {
        return ctx.com_mgr.co_task_mem_alloc_guest(size);
    };
    ctx.mfplay_mgr.set_host(std::move(host));
}

/// install_mfplat_services: the guest heap, task memory, PROPVARIANT / BSTR
/// helpers and guest vtable calls.
void install_mfplat_memory_services(winapi::MfPlatServices& s,
                                    RuntimeContext& ctx, bool is_64bit) {
    s.task_alloc = [&ctx](u64 size) -> GuestAddr {
        return ctx.com_mgr.co_task_mem_alloc_guest(size);
    };
    s.task_free = [&ctx](GuestAddr address) {
        ctx.com_mgr.co_task_mem_free_guest(address);
    };
    // The named property store's values and names (CreateNamedPropertyStore,
    // staged): ole32's PropVariantCopy / PropVariantClear and oleaut32's
    // BSTR allocator.
    s.prop_variant_copy = [&ctx](winapi::Marshaler& m, GuestAddr dst, GuestAddr src) -> u32 {
        return ctx.com_mgr.prop_variant_copy_at(m, dst, src);
    };
    s.prop_variant_clear = [&ctx](winapi::Marshaler& m, GuestAddr pv) -> u32 {
        return ctx.com_mgr.prop_variant_clear_at(m, pv);
    };
    s.bstr_alloc = [&ctx](winapi::Marshaler& m, std::u16string_view text) -> GuestAddr {
        std::vector<Byte> bytes(text.size() * 2);
        for (usize i = 0; i < text.size(); ++i) {
            bytes[i * 2] = static_cast<Byte>(text[i] & 0xFFu);
            bytes[i * 2 + 1] = static_cast<Byte>(text[i] >> 8);
        }
        return ctx.oleaut32_mgr.allocate_bstr_bytes(m, bytes);
    };
    // Buffer storage from the process heap. HeapAlloc gives
    // MEMORY_ALLOCATION_ALIGNMENT (16 x64, 8 x86); a larger alignment
    // (MF_*_BYTE_ALIGNMENT, 2D surfaces) over-allocates and remembers the
    // block HeapFree takes back.
    struct HeapBlocks {
        std::mutex mutex;
        std::map<GuestAddr, GuestAddr> base_of;
    };
    auto blocks = std::make_shared<HeapBlocks>();
    s.heap_alloc = [&ctx, blocks, is_64bit](u64 size, u32 align) -> GuestAddr {
        const u64 natural = is_64bit ? 16u : 8u;
        const u64 a = align < natural ? natural : align;
        const GuestAddr heap = ctx.heap_mgr.get_process_heap();
        if (heap == 0 || size > ~u64{0} - a) return 0;
        const u64 base = ctx.heap_mgr.heap_alloc(heap, 0, a == natural ? size : size + a - 1);
        if (base == 0) return 0;
        const GuestAddr p = static_cast<GuestAddr>((base + a - 1) & ~(a - 1));
        std::lock_guard<std::mutex> lock(blocks->mutex);
        blocks->base_of[p] = static_cast<GuestAddr>(base);
        return p;
    };
    s.heap_free = [&ctx, blocks](GuestAddr address) {
        GuestAddr base = 0;
        {
            std::lock_guard<std::mutex> lock(blocks->mutex);
            auto it = blocks->base_of.find(address);
            if (it == blocks->base_of.end()) return;
            base = it->second;
            blocks->base_of.erase(it);
        }
        (void)ctx.heap_mgr.heap_free(ctx.heap_mgr.get_process_heap(), 0, base);
    };
    s.vtable_call = [&ctx](winapi::Marshaler& m, GuestAddr punk, u32 slot,
                           const u64* args, usize count) -> u32 {
        return ctx.com_mgr.call_guest_slot(m, punk, slot, args, count);
    };
}

/// install_mfplat_services: work-queue guest threads, COM apartments,
/// kernel waits, the thread's message queue and the queues' wake events.
template <typename CallExport>
void install_mfplat_thread_services(winapi::MfPlatServices& s,
                                    RuntimeContext& ctx,
                                    const CallExport& call_export,
                                    bool is_64bit) {
    // A work-queue worker is a guest thread of the process (CreateThread's
    // own path), started from any thread, including the timer.
    s.start_guest_thread = [&ctx](GuestAddr entry, GuestAddr param) -> bool {
        u32 tid = 0;
        const winapi::Handle h = ctx.thread_mgr.create_thread(0, entry, param, 0, &tid);
        if (h == winapi::INVALID_HANDLE || h == 0) return false;
        auto* thread = ctx.thread_mgr.get_thread(tid);
        if (thread == nullptr) {
            (void)ctx.handle_table.close(h);
            return false;
        }
        thread->launched = true;
        ctx.thread_mgr.run_async(tid, entry, param);
        (void)ctx.handle_table.close(h);
        return true;
    };
    s.com_init_mta = [call_export](winapi::Marshaler&) -> u32 {
        u64 hr = 0;
        // CoInitializeEx(NULL, COINIT_MULTITHREADED = 0).
        if (!call_export("ole32.dll", "CoInitializeEx", {0, 0}, hr)) return 0x8000FFFFu;
        return static_cast<u32>(hr);
    };
    s.com_uninit = [call_export](winapi::Marshaler&) {
        u64 ignored = 0;
        (void)call_export("ole32.dll", "CoUninitialize", {}, ignored);
    };
    s.wait_any = [&ctx](winapi::Marshaler&, const u64* handles, u32 n,
                        u32 timeout_ms) -> u32 {
        std::vector<winapi::Handle> h(handles, handles + n);
        return ctx.sync_mgr.wait_for_multiple_objects(n, h.data(), false, timeout_ms);
    };
    // The calling guest thread's message queue is user32's: wait and pump
    // through its exports, with the arrays in guest task memory.
    s.msg_wait_any = [&ctx, call_export, is_64bit](winapi::Marshaler& m,
                                                   const u64* handles, u32 n,
                                                   u32 timeout_ms) -> u32 {
        const u32 ptr = is_64bit ? 8u : 4u;
        GuestAddr arr = 0;
        if (n != 0) {
            arr = ctx.com_mgr.co_task_mem_alloc_guest(u64{n} * ptr);
            if (arr == 0) return 0xFFFFFFFFu;  // WAIT_FAILED
            for (u32 i = 0; i < n; ++i) (void)m.write_ptr(arr + i * ptr, handles[i]);
        }
        u64 r = 0xFFFFFFFFu;
        // MsgWaitForMultipleObjectsEx(n, handles, ms, QS_ALLINPUT 0x4FF, 0).
        if (!call_export("user32.dll", "MsgWaitForMultipleObjectsEx",
                         {n, arr, timeout_ms, 0x4FFu, 0}, r)) {
            r = 0xFFFFFFFFu;
        }
        if (arr != 0) ctx.com_mgr.co_task_mem_free_guest(arr);
        return static_cast<u32>(r);
    };
    s.pump_messages = [&ctx, call_export, is_64bit](winapi::Marshaler&) {
        const GuestAddr msg = ctx.com_mgr.co_task_mem_alloc_guest(is_64bit ? 48u : 28u);
        if (msg == 0) return;
        for (;;) {
            u64 got = 0;
            // PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE).
            if (!call_export("user32.dll", "PeekMessageW", {msg, 0, 0, 0, 1}, got) || got == 0) break;
            u64 ignored = 0;
            (void)call_export("user32.dll", "TranslateMessage", {msg}, ignored);
            (void)call_export("user32.dll", "DispatchMessageW", {msg}, ignored);
        }
        ctx.com_mgr.co_task_mem_free_guest(msg);
    };
    // The queues' wake events: kernel events SetEvent reaches from any
    // thread, also at teardown.
    s.create_event = [&ctx]() -> u64 {
        const winapi::Handle h = ctx.sync_mgr.create_event(false, false, "");
        return h == winapi::INVALID_HANDLE ? 0 : h;
    };
    s.set_event = [&ctx](u64 h) {
        (void)ctx.sync_mgr.set_event(static_cast<winapi::Handle>(h));
    };
    s.close_handle = [&ctx](u64 h) {
        (void)ctx.handle_table.close(static_cast<winapi::Handle>(h));
    };
}

/// install_mfplat_services: capsule file access, the clock, the transform
/// registry and COM / Windows Runtime activation through guest exports.
template <typename Call>
void install_mfplat_runtime_services(winapi::MfPlatServices& s,
                                     RuntimeContext& ctx, const Call& call) {
    s.files = std::make_shared<winapi::Kernel32MfFileIo>(ctx.mfplat_mgr.runtime());
    // MFGetSystemTime's clock.
    s.now_100ns = []() -> u64 { return virtual_monotonic_ns() / 100; };
    // HKEY_LOCAL_MACHINE for the transform registry (MFTRegister / MFTEnum* /
    // the plug-in control): the capsule's registry, the one advapi32 serves.
    s.registry = std::make_shared<winapi::CapsuleMfRegistry>(ctx.registry);
    // CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, iid, out) through
    // ole32's export on the calling guest thread (a by-CLSID transform's
    // activation), the CLSID and IID in guest task memory.
    s.co_create_instance = [&ctx, call](winapi::Marshaler& m, const winapi::MfGuid& clsid,
                                        const winapi::MfGuid& iid, GuestAddr out) -> u32 {
        constexpr u32 REGDB_E_CLASSNOTREG = 0x80040154u;
        using vitreo::winapi::hresult::E_OUTOFMEMORY;
        constexpr u32 CLSCTX_INPROC_SERVER = 0x1;
        const auto fn = ctx.thunk_registry.get_thunk_address("ole32.dll", "CoCreateInstance");
        if (fn.is_err()) return REGDB_E_CLASSNOTREG;
        const GuestAddr ids = ctx.com_mgr.co_task_mem_alloc_guest(32);
        if (ids == 0) return E_OUTOFMEMORY;
        if (m.write_struct<winapi::MfGuid>(ids, clsid).is_err() ||
            m.write_struct<winapi::MfGuid>(ids + 16, iid).is_err()) {
            ctx.com_mgr.co_task_mem_free_guest(ids);
            return E_OUTOFMEMORY;
        }
        const u64 args[5] = {ids, 0, CLSCTX_INPROC_SERVER, ids + 16, out};
        const u32 hr = static_cast<u32>(call(fn.value(), args, 5));
        ctx.com_mgr.co_task_mem_free_guest(ids);
        return hr;
    };
    // RoActivateInstance(class id, out) through combase's exports on the
    // calling guest thread (the media extension activate's ActivateObject):
    // the class id as an HSTRING made with WindowsCreateString.
    s.ro_activate_instance = [&ctx, call](winapi::Marshaler& m, std::u16string_view class_id, GuestAddr out) -> u32 {
        constexpr u32 REGDB_E_CLASSNOTREG = 0x80040154u;
        using vitreo::winapi::hresult::E_OUTOFMEMORY;
        const auto create = ctx.thunk_registry.get_thunk_address("combase.dll", "WindowsCreateString");
        const auto activate = ctx.thunk_registry.get_thunk_address("combase.dll", "RoActivateInstance");
        const auto remove = ctx.thunk_registry.get_thunk_address("combase.dll", "WindowsDeleteString");
        if (create.is_err() || activate.is_err() || remove.is_err()) return REGDB_E_CLASSNOTREG;
        const u64 bytes = (class_id.size() + 1) * 2 + 8;
        const GuestAddr buf = ctx.com_mgr.co_task_mem_alloc_guest(bytes);
        if (buf == 0) return E_OUTOFMEMORY;
        for (usize i = 0; i < class_id.size(); ++i) (void)m.write_u16(buf + i * 2, class_id[i]);
        (void)m.write_u16(buf + class_id.size() * 2, 0);
        const GuestAddr hs = buf + (class_id.size() + 1) * 2;
        (void)m.write_ptr(hs, 0);
        const u64 ca[3] = {buf, class_id.size(), hs};
        u32 hr = static_cast<u32>(call(create.value(), ca, 3));
        if ((hr & 0x80000000u) == 0) {
            const u64 h = m.read_ptr(hs).value_or(0);
            const u64 aa[2] = {h, out};
            hr = static_cast<u32>(call(activate.value(), aa, 2));
            const u64 da[1] = {h};
            (void)call(remove.value(), da, 1);
        }
        ctx.com_mgr.co_task_mem_free_guest(buf);
        return hr;
    };
    // HSTRINGs of the Windows Runtime media properties
    // (MFCreatePropertiesFromMediaType): combase's WindowsCreateString,
    // WindowsGetStringRawBuffer and WindowsDeleteString on the calling guest
    // thread (the same installer the tests run against combase).
    winapi::install_combase_hstring_services(
        s, [&ctx, call](const char* dll, const char* name, const std::vector<u64>& args, u64& ret) -> bool {
            const auto fn = ctx.thunk_registry.get_thunk_address(dll, name);
            if (fn.is_err()) return false;
            ret = call(fn.value(), args.data(), args.size());
            return true;
        });
    // IMarshal on the MF objects Windows marshals (decided: ole32's
    // free-threaded marshaler, switched on at M7):
    // CoCreateFreeThreadedMarshaler(punkOuter, ppunkMarshal) through ole32's
    // export on the calling guest thread.
    s.create_free_threaded_marshaler = [&ctx, call](winapi::Marshaler&, GuestAddr outer, GuestAddr out) -> u32 {
        using vitreo::winapi::hresult::E_NOINTERFACE;
        const auto fn = ctx.thunk_registry.get_thunk_address("ole32.dll", "CoCreateFreeThreadedMarshaler");
        if (fn.is_err()) return E_NOINTERFACE;
        const u64 args[2] = {outer, out};
        return static_cast<u32>(call(fn.value(), args, 2));
    };
}

/// install_mfplat_services: the D3D11 owner, the renderers' audio device and
/// video presentation, the display and the process id.
void install_mfplat_presentation_services(winapi::MfPlatServices& s,
                                          RuntimeContext& ctx) {
    // The D3D11 owner, for the DXGI device manager, DXGI buffers, sample
    // allocator and the decoders' D3D11 mode. Staged: only the M4 objects
    // call it, and nothing in production creates them while the gate is off.
    s.d3d11 = std::make_shared<winapi::D3D11MediaBridge>(ctx.d3d11_mgr);
    // Renderers (staged: only the SAR / EVR objects call these, and nothing
    // in production creates them while the gate is off). The SAR plays on the process
    // audio device and lists its types from ole32's render endpoint; the EVR
    // presents into the HWND's video overlay (the DirectShow video renderer's
    // path) sized by the window manager's client rectangle.
    s.audio_renderer = [&ctx]() -> audio::IAudioRenderer* { return ctx.com_mgr.audio_renderer(); };
    s.audio_endpoint = [&ctx](winapi::MfPlatServices::AudioEndpoint& ep) {
        return ctx.com_mgr.render_endpoint_info(ep.id, ep.mix);
    };
    s.present_video = [&ctx](u64 hwnd, const u8* rgba, i32 width, i32 height, i32 dl, i32 dt, i32 dw, i32 dh) {
        ctx.cocoa_bridge.present_video_overlay(static_cast<windowing::HWND>(hwnd), rgba, width, height, dl, dt, dw,
                                               dh);
    };
    s.hide_video = [&ctx](u64 hwnd) {
        ctx.cocoa_bridge.hide_video_overlay(static_cast<windowing::HWND>(hwnd));
    };
    s.client_size = [&ctx](u64 hwnd, i32& width, i32& height) {
        const auto rect = ctx.hwnd_mgr.client_rect(static_cast<windowing::HWND>(hwnd));
        if (!rect) return false;
        width = rect->width();
        height = rect->height();
        return true;
    };
    // The EVR's display: the primary display mode (SM_CXSCREEN /
    // SM_CYSCREEN, a ChangeDisplaySettings mode while it lasts); none
    // without a display (the default presenter cannot be made then).
    s.display_size = [&ctx](i32& width, i32& height) {
        bool vw = false, vh = false;
        width = ctx.u32_ext_mgr.system_metric(0 /* SM_CXSCREEN */, 0, vw);
        height = ctx.u32_ext_mgr.system_metric(1 /* SM_CYSCREEN */, 0, vh);
        return vw && vh && width > 0 && height > 0;
    };
    // IMFVideoMixerBitmap::SetAlphaBitmap(GDI): the bitmap selected into
    // a memory DC (Learn MFVideoAlphaBitmap: hdc), top-down B, G, R, A.
    s.read_dc_bitmap = [&ctx](u64 hdc, i32& width, i32& height, std::vector<u8>& bgra) {
        const auto h = static_cast<winapi::Handle>(hdc);
        if (ctx.gdi_mgr.object_type(h) != winapi::OBJ_MEMDC_TYPE) return false;
        bool ok = false;
        (void)ctx.gdi_mgr.read_device_surface(h, [&](const winapi::GdiManager::ReadOnlyDeviceSurface& sf) {
            if (!sf.rgba || sf.width <= 0 || sf.height <= 0) return;
            width = sf.width;
            height = sf.height;
            const usize n = static_cast<usize>(sf.width) * static_cast<usize>(sf.height);
            bgra.resize(n * 4);
            for (usize i = 0; i < n; ++i) {
                bgra[i * 4 + 0] = sf.rgba[i * 4 + 2];
                bgra[i * 4 + 1] = sf.rgba[i * 4 + 1];
                bgra[i * 4 + 2] = sf.rgba[i * 4 + 0];
                bgra[i * 4 + 3] = sf.rgba[i * 4 + 3];
            }
            ok = true;
        });
        return ok;
    };
    // The high dword of topology node ids (recorded: the process id).
    s.process_id = [&ctx]() -> u32 { return ctx.process_mgr.get_current_process_id(); };
}

/// mfplat.dll platform-core services (MfPlatServices): the guest heap, guest
/// calls on the calling guest thread, real guest worker threads for the work
/// queues, COM apartments, kernel waits and the thread's message queue
/// through user32's own exports, capsule file access through kernel32's, and
/// the MFGetSystemTime clock. The components using them are staged for M7;
/// this wiring only makes them complete.
void install_mfplat_services(cpu::CpuState& cpu, GuestMemory& memory,
                             RuntimeContext& ctx, bool is_64bit) {
    winapi::MfPlatServices s = ctx.mfplat_mgr.services();
    install_mfplat_memory_services(s, ctx, is_64bit);
    const auto call = [&cpu, &memory, &ctx, is_64bit](
                          GuestAddr fn, const u64* args, usize count) -> u64 {
        return run_guest_callback(active_guest_cpu_or(cpu), memory,
                                  ctx.thunk_registry, ctx.process_mgr, fn,
                                  args, count, is_64bit);
    };
    s.function_call = [call](winapi::Marshaler&, GuestAddr fn, const u64* args,
                             usize count) -> u64 { return call(fn, args, count); };
    const auto call_export = [&ctx, call](const char* dll, const char* name,
                                          std::initializer_list<u64> args,
                                          u64& ret) -> bool {
        const auto fn = ctx.thunk_registry.get_thunk_address(dll, name);
        if (fn.is_err()) return false;
        const std::vector<u64> a(args);
        ret = call(fn.value(), a.data(), a.size());
        return true;
    };
    install_mfplat_thread_services(s, ctx, call_export, is_64bit);
    install_mfplat_runtime_services(s, ctx, call);
    install_mfplat_presentation_services(s, ctx);
    std::shared_ptr<winapi::MfRegistry> registry = s.registry;
    ctx.mfplat_mgr.set_services(std::move(s));
    // The per-process half of the gate (register_all_dlls read VITREO_WS8):
    // built-ins and capsule seeds, or their removal.
    winapi::bring_up_media_foundation(ctx.mfplat_mgr, *registry, ctx.media_foundation_enabled);
    // D3D11 decoder caps follow the same gate.
    ctx.d3d11_mgr.set_media_decoder_caps(ctx.media_foundation_enabled);
    // The Windows.Media.MediaProperties runtime classes (RoGetActivationFactory
    // / RoActivateInstance) are mfplat's at M7; with VITREO_WS8=0 combase
    // refuses them as before (REGDB_E_CLASSNOTREG).
    if (ctx.media_foundation_enabled) {
        ctx.combase_mgr.set_external_factory(
            [&ctx](winapi::Marshaler& m, std::u16string_view cls, GuestAddr iid, GuestAddr out) {
                return winapi::mf_get_media_properties_factory(ctx.mfplat_mgr, m, cls, iid, out);
            });
    } else {
        ctx.combase_mgr.set_external_factory({});
    }
}

} // namespace

void install_media_callbacks(
    cpu::CpuState& cpu, GuestMemory& memory, RuntimeContext& ctx,
    bool is_64bit, u64 peb_address) {
    // Wire up multimedia timer callbacks. The scheduler owns *when* a timer
    // fires; this owns *how* guest code runs, because a TIMEPROC needs a guest
    // stack and TEB that only this layer can build.
    //
    // The context is built once, on first fire, and reused for every later
    // callback. Building one per callback would leak a stack and a TEB per
    // tick - guest allocations are owned by the address space and are not
    // reclaimed individually - which at a video decoder's tick rate exhausts
    // the guest address space in minutes.
    ctx.winmm_mgr.timers().set_proc_invoker(
        [&memory, &ctx, is_64bit, peb_address](GuestAddr proc, u32 timer_id, u64 user_data) {
            static const bool timer_diag =
                switches::diag::mm_timer_diag.enabled();
            if (timer_diag) {
                std::fprintf(stderr,
                             "[mm-timer-diag] callback-enter id=%u "
                             "proc=0x%08llx user=0x%llx\n",
                             timer_id,
                             static_cast<unsigned long long>(proc),
                             static_cast<unsigned long long>(user_data));
                std::fflush(stderr);
            }
            // Vitreo-owned service thread: it is a real distinct thread from
            // the guest's point of view, so it gets its own id rather than
            // impersonating the main thread (tid 1), which would make the
            // message-loop code treat it as the UI thread.
            constexpr u32 TIMER_SERVICE_TID = 0xF0000001u;

            static thread_local bool initialised = false;
            static thread_local GuestThreadContext gtc{};
            if (!initialised) {
                initialised = true;
                winapi::ThreadManager::set_current_thread_id(TIMER_SERVICE_TID);
                ctx.thread_mgr.add_service_thread(TIMER_SERVICE_TID);
                init_thread_jit_state(memory);

                GuestThreadContextParams params{};
                params.is_64bit = is_64bit;
                params.peb_address = peb_address;
                gtc = create_guest_thread_context(memory, ctx, params,
                                                  TIMER_SERVICE_TID);
                if (!gtc.valid()) {
                    VITREO_TRACE("[winmm] timer thread context allocation failed; "
                                 "TIMEPROC dispatch disabled\n");
                }
            }
            if (!gtc.valid()) return;

            // Rebuild the CpuState per callback so the stack pointer resets:
            // a TIMEPROC that leaves the stack unbalanced must not bleed into
            // the next tick.
            cpu::CpuState timer_cpu = make_guest_cpu_state(memory, gtc, is_64bit);

            // void CALLBACK TimeProc(UINT uTimerID, UINT uMsg, DWORD_PTR dwUser,
            //                        DWORD_PTR dw1, DWORD_PTR dw2)
            const u64 args[5] = {timer_id, 0, user_data, 0, 0};
            const u64 result = run_guest_callback(
                timer_cpu, memory, ctx.thunk_registry, ctx.process_mgr, proc,
                args, 5, is_64bit, nullptr,
                GuestCallbackKind::TimerProcedure);
            if (timer_diag) {
                std::fprintf(stderr,
                             "[mm-timer-diag] callback-exit id=%u result=0x%llx\n",
                             timer_id,
                             static_cast<unsigned long long>(result));
                std::fflush(stderr);
            }
        }
    );

    // GPU completion events (ID3D11Fence/ID3D12Fence::SetEventOnCompletion,
    // ID3D11DeviceContext3::Flush1): the graphics frontends ask, the kernel
    // object manager sets the guest event.
    winapi::GpuEventSignaler::instance().set_signal_function(
        [&ctx](u64 handle) {
            (void)ctx.sync_mgr.set_event(static_cast<winapi::Handle>(handle));
        });

    // Event-mode timers carry a HANDLE in place of a function pointer and need
    // no guest context at all.
    ctx.winmm_mgr.timers().set_event_signaler(
        [&ctx](u32 handle, bool pulse) {
            // TIME_CALLBACK_EVENT_PULSE calls PulseEvent (Learn
            // timeSetEvent; winmm_timer_probe pulse_manual_after).
            if (pulse) {
                (void)ctx.sync_mgr.pulse_event(static_cast<winapi::Handle>(handle));
            } else {
                (void)ctx.sync_mgr.set_event(static_cast<winapi::Handle>(handle));
            }
        }
    );

    // waveOut callbacks are completed by a WinmmManager-owned service thread.
    // Give that thread a persistent guest stack/TEB, just like multimedia
    // timers, and never execute guest code on CoreAudio's real-time thread.
    // HWAVEOUT and the DWORD_PTR arguments keep all 64 bits on x64.
    ctx.winmm_mgr.set_wave_callback_invoker(
        [&memory, &ctx, is_64bit, peb_address](GuestAddr proc, u64 wave_handle, u32 message,
                           u64 instance, u64 param1, u64 param2) {
            constexpr u32 WAVE_SERVICE_TID = 0xF0000002u;

            static thread_local bool initialised = false;
            static thread_local GuestThreadContext gtc{};
            if (!initialised) {
                initialised = true;
                winapi::ThreadManager::set_current_thread_id(WAVE_SERVICE_TID);
                ctx.thread_mgr.add_service_thread(WAVE_SERVICE_TID);
                init_thread_jit_state(memory);

                GuestThreadContextParams params{};
                params.is_64bit = is_64bit;
                params.peb_address = peb_address;
                gtc = create_guest_thread_context(memory, ctx, params,
                                                  WAVE_SERVICE_TID);
                if (!gtc.valid()) {
                    VITREO_TRACE(
                        "[winmm] wave callback thread context allocation "
                        "failed; waveOutProc dispatch disabled\n");
                }
            }
            if (!gtc.valid()) return;

            cpu::CpuState wave_cpu =
                make_guest_cpu_state(memory, gtc, is_64bit);
            // void CALLBACK waveOutProc(HWAVEOUT, UINT, DWORD_PTR,
            //                           DWORD_PTR, DWORD_PTR)
            const u64 args[5] = {
                wave_handle, message, instance, param1, param2
            };
            (void)run_guest_callback(wave_cpu, memory, ctx.thunk_registry,
                                     ctx.process_mgr, proc, args, 5, is_64bit);
        }
    );
    // WOM_OPEN / WOM_CLOSE run on the guest thread inside waveOutOpen /
    // waveOutClose, before they return (s7_winmm_probe fn_open_cbs).
    ctx.winmm_mgr.set_wave_sync_callback_invoker(
        [&cpu, &memory, &ctx, is_64bit](GuestAddr proc, u64 wave_handle,
                                        u32 message, u64 instance, u64 param1,
                                        u64 param2) {
            const u64 args[5] = {
                wave_handle, message, instance, param1, param2
            };
            (void)run_guest_callback(active_guest_cpu_or(cpu), memory,
                                     ctx.thunk_registry, ctx.process_mgr,
                                     proc, args, 5, is_64bit);
        }
    );
    // mmio: custom MMIOPROCs (mmioInstallIOProc / MMIOINFO.pIOProc) run on
    // the guest thread that called the mmio function, and return LRESULT.
    {
        winapi::WinmmManager::MmioServices mmio = ctx.winmm_mgr.mmio_services();
        mmio.call = [&cpu, &memory, &ctx](GuestAddr proc, const u64* args, usize count,
                                          bool is_mod_64bit) -> u64 {
            return run_guest_callback(active_guest_cpu_or(cpu), memory, ctx.thunk_registry,
                                      ctx.process_mgr, proc, args, count, is_mod_64bit);
        };
        ctx.winmm_mgr.set_mmio_services(std::move(mmio));
    }
    ctx.winmm_mgr.set_wave_window_notifier(
        [&ctx](u64 hwnd, u32 message, u64 wave_handle, u64 param1) {
            return ctx.msgsend_mgr.post_message(
                static_cast<windowing::HWND>(hwnd), message,
                wave_handle, param1);
        }
    );
    ctx.winmm_mgr.set_wave_thread_notifier(
        [&ctx](u32 thread_id, u32 message, u64 wave_handle, u64 param1) {
            return ctx.msgsend_mgr.post_thread_message(
                thread_id, message, wave_handle, param1);
        }
    );
    ctx.winmm_mgr.set_wave_event_signaler([&ctx](u64 handle) {
        return ctx.sync_mgr.set_event(static_cast<winapi::Handle>(handle));
    });
    ctx.winmm_mgr.set_window_validator([&ctx](u64 hwnd) {
        return ctx.hwnd_mgr.is_valid(static_cast<windowing::HWND>(hwnd)) ||
               ipc::hwnd_registry_is_window(static_cast<u32>(hwnd));
    });
    // Each concurrently open HWAVEOUT (and the PlaySound voice) gets its own
    // host stream; RuntimeContext's wave_output backs the first.
    ctx.winmm_mgr.set_wave_output_factory(
        [] { return windowing::create_wave_output(); });

    install_mfplat_services(cpu, memory, ctx, is_64bit);
    install_mfplay_hooks(cpu, memory, ctx, is_64bit, peb_address);

    ctx.fls_mgr.set_cleanup_callback(
        [&cpu, &memory, &ctx, is_64bit](GuestAddr callback, u64 value) {
            auto& active_cpu = active_guest_cpu_or(cpu);
            (void)run_guest_callback(active_cpu, memory, ctx.thunk_registry,
                ctx.process_mgr, callback, &value, 1, is_64bit);
        });
}

} // namespace vitreo::cli

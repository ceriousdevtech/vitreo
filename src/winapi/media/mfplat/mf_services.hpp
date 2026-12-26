// SPDX-License-Identifier: LGPL-2.1-only

/// @file mf_services.hpp
/// @brief What the mfplat components need from the rest of the runtime,
/// injected so the components stay testable without a process: guest task
/// memory, guest heap memory, calls into guest COM objects and guest
/// functions, guest threads, COM apartment setup, handle waits, file I/O and
/// the clock. Plus MfRuntime: the object table and these services together,
/// with the IUnknown calls that short-circuit Vitreo's own cells.

#pragma once

#include <vitreo/common.hpp>
#include "audio/contracts/audio_renderer.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/media/mfplat/mf_object_table.hpp"

#include <array>
#include <functional>
#include <mutex>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vitreo::winapi::inline mfplat {

class MfFileIo;
class MfRegistry;
class MfD3D11Bridge;
}  // namespace vitreo::winapi::mfplat


namespace vitreo::winapi::inline mfplat {

struct MfPlatServices {
    /// CoTaskMemAlloc / CoTaskMemFree: memory the guest frees itself
    /// (PropVariantClear, CoTaskMemFree).
    std::function<GuestAddr(u64 size)> task_alloc;
    std::function<void(GuestAddr address)> task_free;
    /// Buffer storage (media buffers, MFHeapAlloc): @p align is a power of
    /// two. Large sizes may be a lazily committed region. 0 on failure.
    std::function<GuestAddr(u64 size, u32 align)> heap_alloc;
    std::function<void(GuestAddr address)> heap_free;
    /// Call slot @p slot of guest COM object @p punk (args[0] is @p punk).
    std::function<u32(Marshaler& m, GuestAddr punk, u32 slot, const u64* args, usize count)>
        vtable_call;
    /// Call guest function @p fn (stdcall on x86) with @p args.
    std::function<u64(Marshaler& m, GuestAddr fn, const u64* args, usize count)> function_call;
    /// Start a detached guest thread running thunk @p entry with @p param.
    std::function<bool(GuestAddr entry, GuestAddr param)> start_guest_thread;
    /// CoInitializeEx(NULL, COINIT_MULTITHREADED) / CoUninitialize on the
    /// calling guest thread.
    std::function<u32(Marshaler& m)> com_init_mta;
    std::function<void(Marshaler& m)> com_uninit;
    /// WaitForMultipleObjects(n, handles, FALSE, timeout_ms) on the calling
    /// guest thread: WAIT_OBJECT_0 + i, WAIT_ABANDONED_0 + i, WAIT_TIMEOUT
    /// (0x102) or WAIT_FAILED (0xFFFFFFFF). Blocks; never polls.
    std::function<u32(Marshaler& m, const u64* handles, u32 n, u32 timeout_ms)> wait_any;
    /// MsgWaitForMultipleObjectsEx(n, handles, timeout_ms, QS_ALLINPUT, 0):
    /// WAIT_OBJECT_0 + n when a message is ready for the calling guest thread.
    std::function<u32(Marshaler& m, const u64* handles, u32 n, u32 timeout_ms)> msg_wait_any;
    /// PeekMessageW(PM_REMOVE) / TranslateMessage / DispatchMessageW until
    /// the calling guest thread's queue is empty.
    std::function<void(Marshaler& m)> pump_messages;
    /// A guest auto-reset event (CreateEventW(NULL, FALSE, FALSE, NULL)),
    /// SetEvent (callable from any thread, also at teardown) and CloseHandle;
    /// the work queues wake their waits with it.
    std::function<u64()> create_event;
    std::function<void(u64 handle)> set_event;
    std::function<void(u64 handle)> close_handle;
    /// Capsule file access (kernel32 FileManager in production).
    std::shared_ptr<MfFileIo> files;
    /// 100 ns ticks of the MFGetSystemTime clock.
    std::function<u64()> now_100ns;
    /// HKEY_LOCAL_MACHINE of the capsule (transform registrations, the
    /// plug-in control's Preferred lists, HardwareMFT). Null: no registry.
    std::shared_ptr<MfRegistry> registry;
    /// CoCreateInstance(clsid, NULL, CLSCTX_INPROC_SERVER, iid, out) on the
    /// calling guest thread: the COM class activation of a by-CLSID
    /// transform. Returns the HRESULT; writes *out as CoCreateInstance does.
    std::function<u32(Marshaler& m, const MfGuid& clsid, const MfGuid& iid, GuestAddr out)> co_create_instance;
    /// RoActivateInstance(activatableClassId, out) on the calling guest
    /// thread (combase: WindowsCreateString, RoActivateInstance,
    /// WindowsDeleteString): the media extension activate's ActivateObject.
    /// Returns the HRESULT; writes *out (an IInspectable) as RoActivateInstance does.
    std::function<u32(Marshaler& m, std::u16string_view class_id, GuestAddr out)> ro_activate_instance;
    /// The D3D11 owner (DXGI device manager, DXGI buffers, sample allocator,
    /// decoders' D3D11 mode). Null: no D3D11.
    std::shared_ptr<MfD3D11Bridge> d3d11;
    /// The Direct3D 9 owner of evr.dll's default presenter: Direct3DCreate9Ex
    /// + IDirect3D9Ex::CreateDeviceEx on the display adapter (windowed,
    /// D3DCREATE_MULTITHREADED | FPU_PRESERVE, as Learn "How to Write an EVR
    /// Presenter" creates its device). Writes the IDirect3DDevice9* (one
    /// reference) and returns its HRESULT. The presenter makes its render
    /// surfaces with the device's CreateOffscreenPlainSurface (slot 36) and
    /// locks them through the surface vtable. Unset: no device (the presenter
    /// refuses a media type with an UNIMPLEMENTED line). Production wiring is
    /// M7's.
    struct D3D9Hooks {
        std::function<u32(Marshaler& m, GuestAddr& device)> create_device;
    } d3d9;
    /// Renderers (unset: the dependent operation fails with its documented
    /// HRESULT). The process audio device; null: no device (the SAR fails
    /// MF_E_NO_AUDIO_PLAYBACK_DEVICE).
    std::function<audio::IAudioRenderer*()> audio_renderer;
    /// The one render endpoint Vitreo exposes (winapi/com/ole32's
    /// IMMDevice::GetId text and its shared-mode mix format, which the SAR
    /// lists its types from). Unset or false: no endpoint (the SAR fails
    /// MF_E_NO_AUDIO_PLAYBACK_DEVICE).
    struct AudioEndpoint {
        std::u16string id;
        audio::PcmFormat mix;
    };
    std::function<bool(AudioEndpoint& out)> audio_endpoint;
    /// Present one finished client-area image (RGBA, top-down, @p w x @p h)
    /// into @p hwnd's video overlay at (@p dl, @p dt, @p dw, @p dh) in client
    /// coordinates (0 size: the whole client area).
    std::function<void(u64 hwnd, const u8* rgba, i32 w, i32 h, i32 dl, i32 dt, i32 dw, i32 dh)>
        present_video;
    /// Remove @p hwnd's video overlay.
    std::function<void(u64 hwnd)> hide_video;
    /// GetClientRect of @p hwnd; false when the window is gone.
    std::function<bool(u64 hwnd, i32& w, i32& h)> client_size;
    /// The display the video renderer presents on (its mode's size: the
    /// EVR's IMFVideoDisplayControl::GetIdealVideoSize maximum). Unset or
    /// false: no display device (the EVR's default presenter cannot be
    /// made: recorded == Sink identity on a desktop-less session).
    std::function<bool(i32& w, i32& h)> display_size;
    /// That display's refresh rate in whole hertz (IDirect3DDevice9's
    /// display mode RefreshRate). Unset or 0: unknown (the EVR's unthinned
    /// rate is then unbounded, Learn "How to Write an EVR Presenter").
    std::function<u32()> display_refresh_hz;
    /// The bitmap selected into guest memory DC @p hdc (GetObject /
    /// GetDIBits of its HBITMAP): @p w x @p h pixels, B, G, R, A bytes,
    /// top-down. False when @p hdc is not a DC with a bitmap.
    std::function<bool(u64 hdc, i32& w, i32& h, std::vector<u8>& bgra)> read_dc_bitmap;
    /// PropVariantCopy / PropVariantClear (ole32, propidl.h) on guest
    /// PROPVARIANTs, and SysAllocStringLen (oleaut32): what the named
    /// property store (CreateNamedPropertyStore) keeps any PROPVARIANT with
    /// and hands its names out as. Unset: CreateNamedPropertyStore fails
    /// E_NOTIMPL with an UNIMPLEMENTED line.
    std::function<u32(Marshaler& m, GuestAddr dst, GuestAddr src)> prop_variant_copy;
    std::function<u32(Marshaler& m, GuestAddr pv)> prop_variant_clear;
    std::function<GuestAddr(Marshaler& m, std::u16string_view text)> bstr_alloc;
    /// GetCurrentProcessId of the guest (the high dword of topology node
    /// TOPOIDs, recorded). Unset: 0.
    std::function<u32()> process_id;
    /// CoCreateFreeThreadedMarshaler(punkOuter, ppunkMarshal) (ole32's
    /// ComCoreManager in production, installed at M7): writes the
    /// marshaler's inner IUnknown to @p out. Unset: the MF objects refuse
    /// IMarshal (MfMarshalHooks).
    std::function<u32(Marshaler& m, GuestAddr outer, GuestAddr out)> create_free_threaded_marshaler;
    /// combase WindowsCreateString(text, length, &out) on the calling guest
    /// thread: a new HSTRING the caller owns (NULL for empty text, as
    /// WindowsCreateString gives it). Returns the HRESULT. The Windows Runtime
    /// media properties (MFCreatePropertiesFromMediaType) hand these out.
    std::function<u32(Marshaler& m, std::u16string_view text, GuestAddr& out)> create_hstring;
    /// combase WindowsGetStringRawBuffer: the text of @p hstring (NULL is the
    /// empty string); nullopt when the handle is not a readable HSTRING.
    std::function<std::optional<std::u16string>(Marshaler& m, GuestAddr hstring)> read_hstring;
    /// combase WindowsDeleteString: releases an HSTRING this side owns (the
    /// result of a guest IPropertyValue::GetString).
    std::function<void(Marshaler& m, GuestAddr hstring)> delete_hstring;
};

/// The object table and the services every component shares.
class MfRuntime {
public:
    MfObjectTable table;
    MfPlatServices services;

    MfRuntime() {
        // IMarshal on the objects that answer it: the free-threaded
        // marshaler through services.create_free_threaded_marshaler.
        MfMarshalHooks h;
        h.create = [this](Marshaler& m, GuestAddr outer, GuestAddr& inner) -> u32 {
            inner = 0;
            if (!services.create_free_threaded_marshaler) return 0x80004002u;  // E_NOINTERFACE
            const GuestAddr out = task_alloc(8);
            if (out == 0) return 0x8007000Eu;
            (void)m.write_ptr(out, 0);
            const u32 hr = services.create_free_threaded_marshaler(m, outer, out);
            inner = static_cast<GuestAddr>(m.read_ptr(out).value_or(0));
            task_free(out);
            return hr;
        };
        h.query = [this](Marshaler& m, GuestAddr punk, GuestAddr riid, GuestAddr out) { return query(m, punk, riid, out); };
        h.release = [this](Marshaler& m, GuestAddr punk) { (void)release(m, punk); };
        table.set_marshal_hooks(std::move(h));
        // An aggregated object's delegating IUnknown (MfObjectTable::create_aggregated).
        MfOuterHooks o;
        o.query = [this](Marshaler& m, GuestAddr punk, GuestAddr riid, GuestAddr out) { return query(m, punk, riid, out); };
        o.add_ref = [this](Marshaler& m, GuestAddr punk) -> u32 {
            if (table.find(punk)) return table.guest_unknown(m, punk, 1) & 0xffffffffu;
            if (!services.vtable_call) return 0;
            const u64 args[1] = {punk};
            return services.vtable_call(m, punk, 1, args, 1);
        };
        o.release = [this](Marshaler& m, GuestAddr punk) -> u32 {
            if (table.find(punk)) return table.guest_unknown(m, punk, 2) & 0xffffffffu;
            return release(m, punk);
        };
        table.set_outer_hooks(std::move(o));
    }
    MfRuntime(const MfRuntime&) = delete;
    MfRuntime& operator=(const MfRuntime&) = delete;
    /// The M1 contracts staged behind the gate (nothing guest-visible
    /// changes while the gate is off). Off in production, where the live
    /// MFCreateAttributes / MFCreateMediaType objects keep today's behaviour:
    /// insertion-order enumeration, GetRepresentation refused, Compare /
    /// IsEqual against a guest-implemented object refused. On in the ctest
    /// fixtures that reach the staged components (and at M7): the recorded
    /// Windows order (by Data1), the AM_MEDIA_TYPE / FORMAT_*
    /// representations, and guest objects read through their vtables.
    bool staged_contracts{false};

    /// The Windows.Media.MediaProperties activation factories handed out
    /// (mf_get_media_properties_factory): a second request while one is
    /// alive gets the same object ("[factory ...] twice same"). Weak: a
    /// factory the guest released is made anew.
    std::mutex winrt_factory_mutex;
    std::array<GuestAddr, 16> winrt_factories{};

    [[nodiscard]] GuestAddr task_alloc(u64 size) const {
        return services.task_alloc ? services.task_alloc(size) : 0;
    }
    void task_free(GuestAddr p) const {
        if (p != 0 && services.task_free) services.task_free(p);
    }

    /// IUnknown::AddRef / Release / QueryInterface on any guest interface:
    /// Vitreo's own cells directly, everything else through its vtable.
    void add_ref(Marshaler& m, GuestAddr punk) {
        if (punk == 0) return;
        if (table.find(punk)) {
            (void)table.add_ref(punk);
            return;
        }
        if (!services.vtable_call) return;
        const u64 args[1] = {punk};
        (void)services.vtable_call(m, punk, 1, args, 1);
    }
    /// Returns the new count when the callee reports one.
    u32 release(Marshaler& m, GuestAddr punk) {
        if (punk == 0) return 0;
        if (table.find(punk)) return table.release(m, punk);
        if (!services.vtable_call) return 0;
        const u64 args[1] = {punk};
        return services.vtable_call(m, punk, 2, args, 1);
    }
    [[nodiscard]] u32 query(Marshaler& m, GuestAddr punk, GuestAddr riid, GuestAddr out) {
        if (table.find(punk)) return table.query_interface(m, punk, riid, out);
        if (!services.vtable_call) {
            if (out != 0) (void)m.write_ptr(out, 0);
            return 0x80004002u;  // E_NOINTERFACE
        }
        const u64 args[3] = {punk, riid, out};
        return services.vtable_call(m, punk, 0, args, 3);
    }
    /// Any other slot of a guest-implemented interface.
    [[nodiscard]] u32 call(Marshaler& m, GuestAddr punk, u32 slot, const u64* args, usize n) {
        if (!services.vtable_call) return 0x80004001u;  // E_NOTIMPL
        return services.vtable_call(m, punk, slot, args, n);
    }
};

} // namespace vitreo::winapi::mfplat

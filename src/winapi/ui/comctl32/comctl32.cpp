#include <cstdlib>
#include "comctl32.hpp"
#include "winapi/ui/comctl32/property_sheet.hpp"
#include "winapi/user32/windows/sdk_creation_layouts.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <vitreo/winapi/hresult.hpp>

namespace vitreo::winapi::inline comctl32 {

thread_local std::vector<ComCtl32Manager::DispatchFrame*>
    ComCtl32Manager::s_dispatch_stack;

ComCtl32Manager::ComCtl32Manager()
    : m_property_sheets(std::make_unique<PropertySheetManager>(*this)) {}
ComCtl32Manager::~ComCtl32Manager() = default;

void ComCtl32Manager::set_thunk_registry(ThunkRegistry* thunks) {
    m_thunks = thunks;
    m_property_sheets->set_thunk_registry(thunks);
}

// =============================================================================
// ComCtl32Manager implementations
// =============================================================================

void ComCtl32Manager::impl_InitCommonControls(Marshaler& /*m*/) const {
    VITREO_TRACE( "[comctl32] InitCommonControls: no-op\n");
    // void return -- nothing to do
}

void ComCtl32Manager::impl_InitCommonControlsEx(Marshaler& m) {
    GuestAddr icc_ptr = m.arg_ptr(0);
    if (icc_ptr != 0) {
        auto size_res = m.read_u32(icc_ptr);
        auto icc_res = m.read_u32(icc_ptr + 4);
        u32 dw_size = size_res.is_ok() ? size_res.value() : 0;
        u32 dw_icc = icc_res.is_ok() ? icc_res.value() : 0;
        VITREO_TRACE("[comctl32] InitCommonControlsEx: dwSize=%u dwICC=0x%08x", dw_size, dw_icc);
        if (dw_icc & 0x01) VITREO_TRACE(" ICC_LISTVIEW");
        if (dw_icc & 0x02) VITREO_TRACE(" ICC_TREEVIEW");
        if (dw_icc & 0x04) VITREO_TRACE(" ICC_BAR");
        if (dw_icc & 0x08) VITREO_TRACE(" ICC_TAB");
        if (dw_icc & 0x10) VITREO_TRACE(" ICC_UPDOWN");
        if (dw_icc & 0x20) VITREO_TRACE(" ICC_PROGRESS");
        if (dw_icc & 0x40) VITREO_TRACE(" ICC_HOTKEY");
        if (dw_icc & 0x80) VITREO_TRACE(" ICC_ANIMATE");
        if (dw_icc & 0xFF) VITREO_TRACE(" ICC_WIN95");
        if (dw_icc & 0x100) VITREO_TRACE(" ICC_DATE");
        if (dw_icc & 0x200) VITREO_TRACE(" ICC_USEREX");
        if (dw_icc & 0x400) VITREO_TRACE(" ICC_COOL");
        if (dw_icc & 0x800) VITREO_TRACE(" ICC_INTERNET");
        if (dw_icc & 0x1000) VITREO_TRACE(" ICC_PAGESCROLLER");
        if (dw_icc & 0x2000) VITREO_TRACE(" ICC_NATIVEFNTCTL");
        if (dw_icc & 0x4000) VITREO_TRACE(" ICC_STANDARD");
        if (dw_icc & 0x8000) VITREO_TRACE(" ICC_LINK");
        VITREO_TRACE(" -> TRUE\n");
    } else {
        VITREO_TRACE("[comctl32] InitCommonControlsEx: NULL ptr -> FALSE\n");
        m.set_return(0);  // FALSE -- NULL lpInitCtrls is invalid
        return;
    }
    m.set_return(1);  // TRUE
}

void ComCtl32Manager::impl_DllGetVersion(Marshaler& m) {
    GuestAddr pdvi = m.arg_ptr(0);
    if (pdvi == 0) {
        m.set_return(0x80070057u); // E_INVALIDARG
        return;
    }

    auto cb_size = m.read_u32(pdvi);
    if (cb_size.is_err()) {
        m.set_return(0x80004005u); // E_FAIL
        return;
    }

    // DLLVERSIONINFO / DLLVERSIONINFO2 common prefix
    // struct {
    //   DWORD cbSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformID;
    // }
    const u32 size = cb_size.value();
    if (size < 20) {
        m.set_return(0x80070057u); // E_INVALIDARG
        return;
    }

    (void)m.write_u32(pdvi + 4, 6);   // dwMajorVersion
    (void)m.write_u32(pdvi + 8, 10);  // dwMinorVersion
    (void)m.write_u32(pdvi + 12, 0);  // dwBuildNumber
    (void)m.write_u32(pdvi + 16, 2);  // dwPlatformID (DLLVER_PLATFORM_WINDOWS)

    VITREO_TRACE("[comctl32] DllGetVersion(pdvi=0x%llx, cbSize=%u) "
                 "-> S_OK (6.10)\n",
                 static_cast<unsigned long long>(pdvi), size);
    m.set_return(0); // S_OK
}

void ComCtl32Manager::impl_LoadIconMetric(Marshaler& m) {
    using hresult::S_OK;
    using hresult::E_INVALIDARG;
    using hresult::E_NOTIMPL;
    constexpr u32 HRESULT_RESOURCE_NAME_NOT_FOUND = 0x80070716u;
    constexpr u32 LIM_LARGE = 1;

    const GuestAddr instance = m.arg_ptr(0);
    const GuestAddr name = m.arg_ptr(1);
    const u32 metric = static_cast<u32>(m.arg(2));
    const GuestAddr icon_out = m.arg_ptr(3);

    if (icon_out == 0 || metric > LIM_LARGE) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (m.write_ptr(icon_out, 0).is_err()) {
        m.set_return(E_INVALIDARG);
        return;
    }
    if (m_resource_mgr == nullptr) {
        m.set_return(E_NOTIMPL);
        return;
    }

    // MAKEINTRESOURCE values occupy the low 16 bits. Named icon groups are a
    // valid Windows case, but Vitreo's current resource walker only assembles
    // group icons by integer ID; fail rather than manufacture one.
    if (name == 0 || name >= 0x10000) {
        m.set_return(name == 0 ? E_INVALIDARG : E_NOTIMPL);
        return;
    }

    const u16 icon_id = static_cast<u16>(name);
    const u32 icon =
        m_resource_mgr->load_icon_metric(instance, icon_id, metric);
    if (icon == 0) {
        m.set_return(HRESULT_RESOURCE_NAME_NOT_FOUND);
        return;
    }
    if (m.write_ptr(icon_out, icon).is_err()) {
        m.set_return(E_INVALIDARG);
        return;
    }

    VITREO_TRACE(
        "[comctl32] LoadIconMetric hinst=0x%x id=%u metric=%u -> 0x%x\n",
        instance, static_cast<unsigned>(icon_id), metric, icon);
    m.set_return(S_OK);
}

bool ComCtl32Manager::is_calling_thread_owner(windowing::HWND hwnd) const {
    if (m_hwnd_mgr == nullptr) {
        return false;
    }
    const auto owner = m_hwnd_mgr->owner_thread_id(hwnd);
    return owner.has_value() &&
           *owner == ThreadManager::get_current_thread_id_static();
}

bool ComCtl32Manager::set_window_subclass(
    windowing::HWND hwnd, GuestAddr proc, u64 id, u64 ref_data
) {
    if (proc == 0 || !is_calling_thread_owner(hwnd)) {
        return false;
    }

    std::lock_guard lock(m_subclass_mutex);
    auto& chain = m_subclasses[hwnd];
    const auto existing = std::find_if(
        chain.begin(), chain.end(),
        [proc, id](const SubclassEntry& entry) {
            return entry.proc == proc && entry.id == id;
        });
    if (existing != chain.end()) {
        existing->ref_data = ref_data;
        return true;
    }

    chain.push_back(SubclassEntry{proc, id, ref_data});
    return true;
}

bool ComCtl32Manager::remove_window_subclass(
    windowing::HWND hwnd, GuestAddr proc, u64 id
) {
    if (proc == 0 || !is_calling_thread_owner(hwnd)) {
        return false;
    }

    std::lock_guard lock(m_subclass_mutex);
    const auto map_it = m_subclasses.find(hwnd);
    if (map_it == m_subclasses.end()) {
        return false;
    }

    auto& chain = map_it->second;
    const auto entry_it = std::find_if(
        chain.begin(), chain.end(),
        [proc, id](const SubclassEntry& entry) {
            return entry.proc == proc && entry.id == id;
        });
    if (entry_it == chain.end()) {
        return false;
    }

    chain.erase(entry_it);
    if (chain.empty()) {
        m_subclasses.erase(map_it);
    }
    return true;
}

bool ComCtl32Manager::get_window_subclass(
    windowing::HWND hwnd, GuestAddr proc, u64 id, u64& ref_data
) const {
    if (proc == 0 || !is_calling_thread_owner(hwnd)) {
        return false;
    }

    std::lock_guard lock(m_subclass_mutex);
    const auto map_it = m_subclasses.find(hwnd);
    if (map_it == m_subclasses.end()) {
        return false;
    }

    const auto entry_it = std::find_if(
        map_it->second.begin(), map_it->second.end(),
        [proc, id](const SubclassEntry& entry) {
            return entry.proc == proc && entry.id == id;
        });
    if (entry_it == map_it->second.end()) {
        return false;
    }

    ref_data = entry_it->ref_data;
    return true;
}

bool ComCtl32Manager::find_subclass(
    windowing::HWND hwnd, const SubclassKey& key, SubclassEntry& entry
) const {
    std::lock_guard lock(m_subclass_mutex);
    const auto map_it = m_subclasses.find(hwnd);
    if (map_it == m_subclasses.end()) {
        return false;
    }
    const auto entry_it = std::find_if(
        map_it->second.begin(), map_it->second.end(),
        [&key](const SubclassEntry& candidate) {
            return candidate.proc == key.proc && candidate.id == key.id;
        });
    if (entry_it == map_it->second.end()) {
        return false;
    }
    entry = *entry_it;
    return true;
}

u64 ComCtl32Manager::invoke_next(
    DispatchFrame& frame, windowing::HWND hwnd, u32 msg,
    u64 w_param, u64 l_param
) {
    if (!m_guest_call) {
        return 0;
    }

    while (frame.next < frame.order.size()) {
        const SubclassKey key = frame.order[frame.next++];
        SubclassEntry entry;
        // A callback removed before its turn must not be invoked. Reference
        // data updates made during dispatch are observed by later callbacks.
        if (!find_subclass(frame.hwnd, key, entry)) {
            continue;
        }

        const u64 args[6] = {
            static_cast<u64>(hwnd),
            static_cast<u64>(msg),
            w_param,
            l_param,
            entry.id,
            entry.ref_data,
        };
        VITREO_TRACE(
            "[comctl32] subclass hwnd=0x%x msg=0x%x proc=0x%llx "
            "id=0x%llx ref=0x%llx\n",
            frame.hwnd, msg,
            static_cast<unsigned long long>(entry.proc),
            static_cast<unsigned long long>(entry.id),
            static_cast<unsigned long long>(entry.ref_data));
        return m_guest_call(entry.proc, args, 6, frame.is_64bit);
    }

    if (frame.original_wndproc == 0) {
        return 0;
    }
    const u64 args[4] = {
        static_cast<u64>(hwnd),
        static_cast<u64>(msg),
        w_param,
        l_param,
    };
    if (m_window_procedure_call) {
        return m_window_procedure_call(hwnd, msg, w_param, l_param, frame.original_wndproc, frame.is_64bit);
    }
    return m_guest_call(
        frame.original_wndproc, args, 4, frame.is_64bit);
}

u64 ComCtl32Manager::dispatch_window_message(
    windowing::HWND hwnd, u32 msg, u64 w_param, u64 l_param,
    GuestAddr original_wndproc, bool is_64bit
) {
    // VITREO_INPUT_DIAG: the geometry messages a window procedure receives.
    static const bool geometry_diag = std::getenv("VITREO_INPUT_DIAG") != nullptr;
    if (geometry_diag && (msg == 0x0005 || msg == 0x0003 || msg == 0x0047 ||
                          msg == 0x0046 || msg == 0x007E || msg == 0x0024)) {
        std::fprintf(stderr, "[input] wndproc hwnd=0x%llx msg=0x%04x wParam=0x%llx "
                     "lParam=0x%llx\n", static_cast<unsigned long long>(hwnd), msg,
                     static_cast<unsigned long long>(w_param),
                     static_cast<unsigned long long>(l_param));
    }
    DispatchFrame frame;
    frame.manager = this;
    frame.hwnd = hwnd;
    frame.original_wndproc = original_wndproc;
    frame.is_64bit = is_64bit;

    {
        std::lock_guard lock(m_subclass_mutex);
        const auto it = m_subclasses.find(hwnd);
        if (it != m_subclasses.end()) {
            frame.order.reserve(it->second.size());
            for (auto entry = it->second.rbegin();
                 entry != it->second.rend(); ++entry) {
                frame.order.push_back(SubclassKey{entry->proc, entry->id});
            }
        }
    }

    s_dispatch_stack.push_back(&frame);
    const u64 result = invoke_next(frame, hwnd, msg, w_param, l_param);
    s_dispatch_stack.pop_back();

    // comctl32 releases its per-window subclass property as the window
    // completes WM_NCDESTROY processing.
    constexpr u32 WM_NCDESTROY = 0x0082;
    if (msg == WM_NCDESTROY) {
        std::lock_guard lock(m_subclass_mutex);
        m_subclasses.erase(hwnd);
    }
    return result;
}

void ComCtl32Manager::impl_SetWindowSubclass(Marshaler& m) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr proc = m.arg_ptr(1);
    const u64 id = m.arg(2);
    const u64 ref_data = m.arg(3);
    const bool installed = set_window_subclass(hwnd, proc, id, ref_data);
    VITREO_TRACE(
        "[comctl32] SetWindowSubclass hwnd=0x%x proc=0x%llx "
        "id=0x%llx ref=0x%llx -> %s\n",
        hwnd, static_cast<unsigned long long>(proc),
        static_cast<unsigned long long>(id),
        static_cast<unsigned long long>(ref_data),
        installed ? "TRUE" : "FALSE");
    m.set_return(installed ? 1u : 0u);
}

void ComCtl32Manager::impl_GetWindowSubclass(Marshaler& m) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr proc = m.arg_ptr(1);
    const u64 id = m.arg(2);
    const GuestAddr ref_data_out = m.arg_ptr(3);
    if (ref_data_out == 0) {
        m.set_return(0);
        return;
    }

    u64 ref_data = 0;
    if (!get_window_subclass(hwnd, proc, id, ref_data) ||
        m.write_ptr(ref_data_out, ref_data).is_err()) {
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void ComCtl32Manager::impl_RemoveWindowSubclass(Marshaler& m) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const GuestAddr proc = m.arg_ptr(1);
    const u64 id = m.arg(2);
    const bool removed = remove_window_subclass(hwnd, proc, id);
    VITREO_TRACE(
        "[comctl32] RemoveWindowSubclass hwnd=0x%x proc=0x%llx "
        "id=0x%llx -> %s\n",
        hwnd, static_cast<unsigned long long>(proc),
        static_cast<unsigned long long>(id),
        removed ? "TRUE" : "FALSE");
    m.set_return(removed ? 1u : 0u);
}

void ComCtl32Manager::impl_DefSubclassProc(Marshaler& m) {
    const auto hwnd = static_cast<windowing::HWND>(m.arg(0));
    const u32 msg = static_cast<u32>(m.arg(1));
    const u64 w_param = m.arg(2);
    const u64 l_param = m.arg(3);

    if (s_dispatch_stack.empty() ||
        s_dispatch_stack.back()->manager != this) {
        VITREO_TRACE(
            "[comctl32] DefSubclassProc outside active subclass dispatch\n");
        m.set_return(0);
        return;
    }

    m.set_return(invoke_next(
        *s_dispatch_stack.back(), hwnd, msg, w_param, l_param));
}

// =============================================================================
// Thunk Registration
// =============================================================================

namespace {

// Flat scroll bars on comctl32 v6 (the version this comctl32 is: DllGetVersion
// 6.10). Learn InitializeFlatSB / FlatSB_SetScrollProp: "Comctl32.dll
// versions 6.00 and higher do not support flat scroll bars"; the window keeps
// standard scroll bars and every FlatSB_* scroll function forwards to its
// USER counterpart. Measured on Windows 11 with a v6 manifest
// (tests/oracle_data/flatsb_probe_v6_{32,64}.expected): InitializeFlatSB is
// TRUE for any handle, an invalid one too, with the last error untouched;
// FlatSB_GetScrollProp / GetScrollPropPtr are FALSE for every property,
// leave the output untouched (a NULL output too) and keep the last error;
// FlatSB_SetScrollProp is FALSE for every property and keeps the last error;
// UninitializeFlatSB is S_OK, also when called again.
// https://learn.microsoft.com/windows/win32/api/commctrl/nf-commctrl-initializeflatsb
void comctl32_InitializeFlatSB(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(1u);
}

// HRESULT UninitializeFlatSB(HWND): S_OK on v6 (measured, every call).
// https://learn.microsoft.com/en-us/windows/win32/api/commctrl/nf-commctrl-uninitializeflatsb
void comctl32_UninitializeFlatSB(Marshaler& m) {
    (void)m.arg(0);
    m.set_return(0u);  // S_OK
}

// BOOL FlatSB_GetScrollProp(HWND, UINT, LPINT) and GetScrollPropPtr
// (PINT_PTR): no flat-scroll properties exist on v6.
// https://learn.microsoft.com/en-us/windows/win32/api/commctrl/nf-commctrl-flatsb_getscrollprop
void get_scroll_prop(Marshaler& m) {
    (void)m.arg_ptr(2);
    m.set_return(0u);
}

// BOOL FlatSB_SetScrollProp(HWND, UINT, INT_PTR, BOOL): FALSE on v6; the x86
// callee pops all four arguments.
// https://learn.microsoft.com/windows/win32/api/commctrl/nf-commctrl-flatsb_setscrollprop
void comctl32_FlatSB_SetScrollProp(Marshaler& m) {
    (void)m.arg(3);
    m.set_return(0u);
}

// Windows 11 26100.9278 x86 comctl32 export table: ordinal 381.
// commctrl.h: HRESULT (HINSTANCE, PCWSTR, int, int, HICON*), stdcall 20.
// Until size-selection is implemented, fail with the proper HRESULT and
// ABI. The generic missing-export fallback cannot unwind an x86 call.
void comctl32_LoadIconWithScaleDown(Marshaler& m) {
            static std::once_flag once;
            std::call_once(once, [] {
                std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comctl32!LoadIconWithScaleDown: icon size selection\n");
            });
            m.set_return(0x80004001u); // E_NOTIMPL
}

// TaskDialogIndirect -- commctrl.h. comctl32.lib imports it by ordinal 345,
// so it must answer to both the name and that ordinal.
void comctl32_TaskDialogIndirect(Marshaler& m, ComCtl32Manager& mgr) {
            m.set_return(mgr.task_dialog_indirect(
                m, m.arg_ptr(0), m.arg_ptr(1), m.arg_ptr(2), m.arg_ptr(3)));
}

// TaskDialog (6 args) -- comctl32.lib imports it by ordinal 344.
void comctl32_TaskDialog(Marshaler& m, ComCtl32Manager& mgr) {
            m.set_return(mgr.task_dialog(
                m, m.arg_ptr(2), m.arg_ptr(3), m.arg_ptr(4),
                static_cast<u32>(m.arg(5)), m.arg_ptr(6), m.arg_ptr(7)));
}

// -- Property sheets (prsht.h): property_sheet.cpp. comctl32.lib imports
// all of them by name, and their ordinals differ between comctl32 v5 and v6
// and between x86 and x64, so they are registered by name only. The
// undecorated CreatePropertySheetPage / PropertySheet exports share the A
// entry point's RVA in both bitnesses.
void comctl32_CreatePropertySheetPageW(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.property_sheets().impl_CreatePropertySheetPage(m, true);
}
void comctl32_CreatePropertySheetPageA(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.property_sheets().impl_CreatePropertySheetPage(m, false);
}
void comctl32_DestroyPropertySheetPage(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.property_sheets().impl_DestroyPropertySheetPage(m);
}
void comctl32_PropertySheetW(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.property_sheets().impl_PropertySheet(m, true);
}
void comctl32_PropertySheetA(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.property_sheets().impl_PropertySheet(m, false);
}
void comctl32_PropSheetFrameProc(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.property_sheets().impl_FrameProc(m);
}

void comctl32_TaskDialogWindowProc(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.task_dialog_window_proc(m);
}
void comctl32_PropSheetPageSubclassProc(Marshaler& m, ComCtl32Manager& mgr) {
    mgr.property_sheets().impl_PageSubclassProc(m);
}

using Mgr = ComCtl32Manager;

// Registered after _TrackMouseEvent, before the optional flat-scroll
// delegates.
void comctl32_ImageList_BeginDrag(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_ImageList_Drag(m, "ImageList_BeginDrag"); }
void comctl32_ImageList_EndDrag(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_ImageList_Drag(m, "ImageList_EndDrag"); }
void comctl32_ImageList_DragEnter(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_ImageList_Drag(m, "ImageList_DragEnter"); }
void comctl32_ImageList_DragLeave(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_ImageList_Drag(m, "ImageList_DragLeave"); }
void comctl32_ImageList_DragMove(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_ImageList_Drag(m, "ImageList_DragMove"); }
void comctl32_ImageList_DragShowNolock(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_ImageList_Drag(m, "ImageList_DragShowNolock"); }
void comctl32_CreateStatusWindowW(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_CreateStatusWindow(m, false); }
void comctl32_CreateStatusWindowA(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_CreateStatusWindow(m, true); }
void comctl32_DrawStatusTextW(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_DrawStatusText(m, false); }
void comctl32_DrawStatusTextA(Marshaler& m, ComCtl32Manager& mgr) { mgr.impl_DrawStatusText(m, true); }

// Registered after _TrackMouseEvent, before the optional flat-scroll
// delegates. Stack bytes are the x86 stdcall argument sizes (commctrl.h).
constexpr ExportRow<Mgr> kComctl32ImageListExports[] = {
    // InitCommonControls -- imported by ordinal #17
    row<Mgr, &Mgr::impl_InitCommonControls>("InitCommonControls", 17, 0),
    row<Mgr, &Mgr::impl_ImageList_Create>("ImageList_Create", 1, 20),
    row<Mgr, &Mgr::impl_ImageList_AddMasked>("ImageList_AddMasked", 2, 12),
    row<Mgr, &Mgr::impl_ImageList_Destroy>("ImageList_Destroy", 3, 4),
    row<Mgr, &Mgr::impl_InitCommonControlsEx>("InitCommonControlsEx", 4, 4),
    row<Mgr, &Mgr::impl_ImageList_GetIconSize>("ImageList_GetIconSize", 5, 12),
    row<Mgr, &Mgr::impl_ImageList_SetIconSize>("ImageList_SetIconSize", 0, 12),
    row<Mgr, &Mgr::impl_ImageList_GetImageCount>("ImageList_GetImageCount", 0, 4),
    row<Mgr, &Mgr::impl_ImageList_SetImageCount>("ImageList_SetImageCount", 0, 8),
    row<Mgr, &Mgr::impl_ImageList_Draw>("ImageList_Draw", 0, 24),
    row<Mgr, &Mgr::impl_ImageList_DrawEx>("ImageList_DrawEx", 0, 40),
    row<Mgr, &Mgr::impl_ImageList_DrawIndirect>("ImageList_DrawIndirect", 0, 4),
    row<Mgr, &Mgr::impl_ImageList_ReplaceIcon>("ImageList_ReplaceIcon", 0, 12),
    row<Mgr, &Mgr::impl_ImageList_Add>("ImageList_Add", 0, 12),
    row<Mgr, &Mgr::impl_ImageList_Replace>("ImageList_Replace", 0, 16),
    row<Mgr, &Mgr::impl_ImageList_Remove>("ImageList_Remove", 0, 8),
    row<Mgr, &Mgr::impl_ImageList_SetBkColor>("ImageList_SetBkColor", 0, 8),
    row<Mgr, &Mgr::impl_ImageList_GetBkColor>("ImageList_GetBkColor", 0, 4),
    row<Mgr, &Mgr::impl_ImageList_GetIcon>("ImageList_GetIcon", 0, 12),
    row<Mgr, &Mgr::impl_ImageList_LoadImageA>("ImageList_LoadImageA", 0, 28),
    row<Mgr, &Mgr::impl_ImageList_LoadImageW>("ImageList_LoadImageW", 0, 28),
    row<Mgr, &Mgr::impl_ImageList_LoadImageA>("ImageList_LoadImage", 0, 28),
    row<Mgr, &Mgr::impl_ImageList_GetImageInfo>("ImageList_GetImageInfo", 0, 12),
    row<Mgr, comctl32_ImageList_BeginDrag>("ImageList_BeginDrag", 0, 16),
    row<Mgr, comctl32_ImageList_EndDrag>("ImageList_EndDrag", 0, 0),
    row<Mgr, comctl32_ImageList_DragEnter>("ImageList_DragEnter", 0, 12),
    row<Mgr, comctl32_ImageList_DragLeave>("ImageList_DragLeave", 0, 4),
    row<Mgr, comctl32_ImageList_DragMove>("ImageList_DragMove", 0, 8),
    row<Mgr, comctl32_ImageList_DragShowNolock>("ImageList_DragShowNolock", 0, 4),
    row<Mgr, &Mgr::impl_ImageList_SetOverlayImage>("ImageList_SetOverlayImage", 0, 12),
    row<Mgr, &Mgr::impl_ImageList_Duplicate>("ImageList_Duplicate", 0, 4),
    row<Mgr, &Mgr::impl_ImageList_Copy>("ImageList_Copy", 0, 20),
    row<Mgr, &Mgr::impl_ImageList_Merge>("ImageList_Merge", 0, 24),
    row<Mgr, &Mgr::impl_CreateToolbarEx>("CreateToolbarEx", 0, 52),
    row<Mgr, comctl32_CreateStatusWindowW>("CreateStatusWindowW", 0, 16),
    row<Mgr, comctl32_CreateStatusWindowA>("CreateStatusWindowA", 0, 16),
    row<Mgr, comctl32_CreateStatusWindowA>("CreateStatusWindow", 0, 16),
    row<Mgr, comctl32_DrawStatusTextW>("DrawStatusTextW", 0, 16),
    row<Mgr, comctl32_DrawStatusTextA>("DrawStatusTextA", 0, 16),
    row<Mgr, comctl32_DrawStatusTextA>("DrawStatusText", 0, 16),
    // DllGetVersion (1 arg: DLLVERSIONINFO*, stdcall_bytes=4)
    row<Mgr, &Mgr::impl_DllGetVersion>("DllGetVersion", 0, 4),
    row<Mgr, &Mgr::impl_ImageList_Write>("ImageList_Write", 0, 8),
    row<Mgr, &Mgr::impl_ImageList_Read>("ImageList_Read", 0, 4),
    row<Mgr, &Mgr::impl_ImageList_GetDragImage>("ImageList_GetDragImage", 0, 8),
};

// Registered after the optional flat-scroll delegates.
constexpr ExportRow<Mgr> kComctl32TailExports[] = {
    row<Mgr, comctl32_InitializeFlatSB>(sdk_creation::InitializeFlatSBName, 0,
        sdk_creation::InitializeFlatSBStackBytes),
    row<Mgr, comctl32_UninitializeFlatSB>(sdk_creation::UninitializeFlatSBName, 0,
        sdk_creation::UninitializeFlatSBStackBytes),
    row<Mgr, get_scroll_prop>(sdk_creation::FlatSB_GetScrollPropName, 0,
        sdk_creation::FlatSB_GetScrollPropStackBytes),
    row<Mgr, get_scroll_prop>(sdk_creation::FlatSB_GetScrollPropPtrName, 0,
        sdk_creation::FlatSB_GetScrollPropPtrStackBytes),
    row<Mgr, comctl32_FlatSB_SetScrollProp>(sdk_creation::FlatSB_SetScrollPropName, 0,
        4 * sizeof(u32)),
    row<Mgr, comctl32_LoadIconWithScaleDown>("LoadIconWithScaleDown", 381, 20),
    // LoadIconMetric is exported by name and ordinal 380 in comctl32 v6.
    row<Mgr, &Mgr::impl_LoadIconMetric>("LoadIconMetric", 380, 16),
    row<Mgr, comctl32_TaskDialogIndirect>("TaskDialogIndirect", 345, 16),
    row<Mgr, comctl32_TaskDialog>("TaskDialog", 344, 32),
    row<Mgr, &Mgr::impl_SetWindowSubclass>("SetWindowSubclass", 410, 16),
    row<Mgr, &Mgr::impl_GetWindowSubclass>("GetWindowSubclass", 411, 16),
    row<Mgr, &Mgr::impl_RemoveWindowSubclass>("RemoveWindowSubclass", 412, 12),
    row<Mgr, &Mgr::impl_DefSubclassProc>("DefSubclassProc", 413, 16),
    row<Mgr, comctl32_CreatePropertySheetPageW>("CreatePropertySheetPageW", 0, 4),
    row<Mgr, comctl32_CreatePropertySheetPageA>("CreatePropertySheetPageA", 0, 4),
    row<Mgr, comctl32_CreatePropertySheetPageA>("CreatePropertySheetPage", 0, 4),
    row<Mgr, comctl32_DestroyPropertySheetPage>("DestroyPropertySheetPage", 0, 4),
    row<Mgr, comctl32_PropertySheetW>("PropertySheetW", 0, 4),
    row<Mgr, comctl32_PropertySheetA>("PropertySheetA", 0, 4),
    row<Mgr, comctl32_PropertySheetA>("PropertySheet", 0, 4),
    // The frame's DLGPROC and the Wizard97 exterior-page SUBCLASSPROC.
    internal_row<Mgr, comctl32_PropSheetFrameProc>("VitreoPropSheetFrameProc", 0, 16),
    internal_row<Mgr, comctl32_PropSheetPageSubclassProc>("VitreoPropSheetPageSubclassProc", 0, 24),
    internal_row<Mgr, comctl32_TaskDialogWindowProc>("VitreoTaskDialogWindowProc", 0, 16),
};

}  // namespace

DllExports create_comctl32_thunks(ComCtl32Manager& mgr, ApiHandler track_mouse,
                                    ApiHandler set_scroll_info, FlatScrollHandlers scroll) {
    DllExports exports;
    exports.entries.reserve(12);
    // Microsoft Learn: _TrackMouseEvent delegates to User32 TrackMouseEvent.
    exports.entries.push_back({"_TrackMouseEvent", 0,
        [track_mouse = std::move(track_mouse)](Marshaler& m) {
            if (track_mouse) track_mouse(m);
            else {
                set_last_error(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
                m.set_return(0);
            }
        }, 4});

    append_rows(exports, kComctl32ImageListExports, mgr);

    // No legacy flat-scroll state is initialized by this runtime. Learn
    // requires forwarding an uninitialized window to standard SetScrollInfo.
    // Preserve its arguments, return value, error behavior and redraw path.
    // A caller building a partial export set must provide the user32 service.
    // https://learn.microsoft.com/windows/win32/api/commctrl/nf-commctrl-flatsb_setscrollinfo
    if (set_scroll_info) {
        exports.entries.push_back(ExportEntry{
            sdk_creation::FlatSB_SetScrollInfoName, 0, std::move(set_scroll_info), sdk_creation::FlatSB_SetScrollInfoStackBytes});
    }

    // Each flat API explicitly delegates to its standard counterpart for an
    // uninitialized HWND. Keep the Marshaler intact, including LastError.
    if (scroll.get_pos) exports.entries.push_back({sdk_creation::FlatSB_GetScrollPosName, 0,
        std::move(scroll.get_pos), sdk_creation::FlatSB_GetScrollPosStackBytes});
    if (scroll.set_pos) exports.entries.push_back({sdk_creation::FlatSB_SetScrollPosName, 0,
        std::move(scroll.set_pos), sdk_creation::FlatSB_SetScrollPosStackBytes});
    if (scroll.get_info) exports.entries.push_back({sdk_creation::FlatSB_GetScrollInfoName, 0,
        std::move(scroll.get_info), sdk_creation::FlatSB_GetScrollInfoStackBytes});
    if (scroll.get_range) exports.entries.push_back({sdk_creation::FlatSB_GetScrollRangeName, 0,
        std::move(scroll.get_range), sdk_creation::FlatSB_GetScrollRangeStackBytes});
    if (scroll.set_range) exports.entries.push_back({sdk_creation::FlatSB_SetScrollRangeName, 0,
        std::move(scroll.set_range), sdk_creation::FlatSB_SetScrollRangeStackBytes});
    if (scroll.enable) exports.entries.push_back({sdk_creation::FlatSB_EnableScrollBarName, 0,
        std::move(scroll.enable), sdk_creation::FlatSB_EnableScrollBarStackBytes});
    if (scroll.show) exports.entries.push_back({sdk_creation::FlatSB_ShowScrollBarName, 0,
        std::move(scroll.show), sdk_creation::FlatSB_ShowScrollBarStackBytes});

    append_rows(exports, kComctl32TailExports, mgr);

    return exports;
}

} // namespace vitreo::winapi::comctl32

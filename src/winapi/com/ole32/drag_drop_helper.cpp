// SPDX-License-Identifier: LGPL-2.1-only
/// @file drag_drop_helper.cpp
/// @brief CLSID_DragDropHelper: the shell drag-image manager object.
///
/// Every behaviour below is measured on Windows 11 x86 and x64
/// (tools/oracle_probe/drag_drop_helper_probe.c,
/// tests/oracle_data/drag_drop_helper_probe{32,64}.expected; both bitnesses
/// and an interactive-session run agree row for row):
///
///  - Activation: one object, IUnknown == IDragSourceHelper ==
///    IDragSourceHelper2 (A), IDropTargetHelper (B), IInitializeWithWindow
///    (C); nothing else answers. pUnkOuter is CLASS_E_NOAGGREGATION.
///  - The source side stores the image in the caller's IDataObject:
///    "DragImageBits" (TYMED_HGLOBAL: a 24-byte header {SIZE, POINT, 32-bit
///    HBITMAP, COLORREF} in both bitnesses, then cx*cy bottom-up 32bpp
///    pixels), "DragContext" (TYMED_ISTREAM, 16 bytes {0, hbmp != NULL, 0,
///    0}), "DragSourceHelperFlags" (only when SetFlags set nonzero flags) and
///    "UsingDefaultDragImage" (InitializeFromWindow without a window image).
///    Every SetData passes fRelease = TRUE. The caller keeps the HBITMAP.
///  - The target side reads those formats back; Windows then shows a
///    layered drag window (SetData "IsShowingLayered" = 1 and "DragWindow").
///    Vitreo has no drag loop and no drag-image window, so that one visual
///    step is reported UNIMPLEMENTED (once) and its two SetData calls are
///    not made: the data object says no layered window is showing.
///    Every other read, write, reference and HRESULT matches Windows.

#include "winapi/com/ole32/drag_drop_helper.hpp"

#include <vitreo/com_iids.hpp>
#include "winapi/core/marshaler.hpp"
#include "ole_guid_internal.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline ole32 {

namespace {

constexpr u32 kS_OK = 0;
constexpr u32 kE_FAIL = 0x80004005u;
constexpr u32 kE_POINTER = 0x80004003u;
constexpr u32 kE_NOINTERFACE = 0x80004002u;
constexpr u32 kE_INVALIDARG = 0x80070057u;
constexpr u32 kE_OUTOFMEMORY = 0x8007000Eu;
constexpr u32 kCLASS_E_NOAGGREGATION = 0x80040110u;

// GUIDs in memory layout; tools/audit_guid_constants.py checks them against
// the SDK headers (shlguid.h, shobjidl.h).
using GuidBytes = std::array<u8, 16>;
constexpr GuidBytes CLSID_DragDropHelper{0x8a, 0x27, 0x57, 0x46, 0x1b, 0x41, 0xd2, 0x11,
                                         0x83, 0x9a, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0xd0};
constexpr GuidBytes IID_IDragSourceHelper{0x86, 0xf7, 0x5b, 0xde, 0x7a, 0x47, 0xd2, 0x11,
                                          0x83, 0x9d, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0xd0};
constexpr GuidBytes IID_IDragSourceHelper2{0x0d, 0x7d, 0xe0, 0x83, 0x5f, 0x0c, 0x63, 0x41,
                                           0xbf, 0x1a, 0x60, 0xb2, 0x74, 0x05, 0x1e, 0x40};
constexpr GuidBytes IID_IDropTargetHelper{0x8b, 0x27, 0x57, 0x46, 0x1b, 0x41, 0xd2, 0x11,
                                          0x83, 0x9a, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0xd0};
constexpr GuidBytes IID_IInitializeWithWindow{0xbd, 0xd4, 0x68, 0x3e, 0x35, 0x71, 0x10, 0x4d,
                                              0x80, 0x18, 0x9f, 0xb6, 0xd9, 0xf3, 0x3f, 0xa1};

Guid to_guid(const GuidBytes& b) {
    Guid g{};
    static_assert(sizeof(Guid) == 16);
    std::memcpy(&g, b.data(), 16);
    return g;
}

// objidl.h / wtypes.h.
constexpr u32 TYMED_HGLOBAL = 1;
constexpr u32 TYMED_ISTREAM = 4;
constexpr u32 DVASPECT_CONTENT = 1;
constexpr u32 GMEM_MOVEABLE = 0x0002;
constexpr u32 SRCCOPY = 0x00CC0020;
constexpr u32 kSetData = 7, kGetData = 3;  // IDataObject vtable slots
constexpr u32 kClrNone = 0xFFFFFFFFu;

// Clipboard format names the object uses (measured; CFSTR_SHELLIDLIST and
// CFSTR_DROPDESCRIPTION are shlobj_core.h's names for two of them).
constexpr std::u16string_view kDragImageBits = u"DragImageBits";
constexpr std::u16string_view kDragContext = u"DragContext";
constexpr std::u16string_view kDragSourceHelperFlags = u"DragSourceHelperFlags";
constexpr std::u16string_view kUsingDefaultDragImage = u"UsingDefaultDragImage";
constexpr std::u16string_view kIsShowingLayered = u"IsShowingLayered";
constexpr std::u16string_view kIsShowingText = u"IsShowingText";
// IDropTargetHelper::DragEnter's reads, in Windows' order, before the
// context is taken; then kDescriptionReads after the image is shown, and
// kDescriptionReads again on every DragOver.
constexpr std::u16string_view kEnterReads[] = {
    u"Shell IDList Array", u"IsShowingText", u"UsingDefaultDragImage",
    u"DragSourceHelperFlags", u"IsComputingImage", u"DisableDragText",
    u"IsComputingImage", u"DropDescription",
};
constexpr std::u16string_view kDescriptionReads[] = {
    u"DisableDragText", u"IsComputingImage", u"DropDescription",
};
// shobjidl_core.h DI_GETDRAGIMAGE.
constexpr std::u16string_view kDiGetDragImage = u"ShellGetDragImage";

// The image InitializeFromWindow stores when the window supplies none
// (measured at 96 DPI; an invalid window gives an empty image).
constexpr i32 kDefaultImageSize = 96;
constexpr i32 kDefaultOffsetX = 48;
constexpr i32 kDefaultOffsetY = 89;

void unimplemented_once(const char* what) {
    static std::mutex mutex;
    static std::set<std::string> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(what).second) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED shell32!%s\n", what);
    }
}

struct HelperObject {
    u32 refs = 1;
    u32 flags = 0;          // IDragSourceHelper2::SetFlags
    u64 owner = 0;          // IInitializeWithWindow::Initialize
    bool entered = false;   // between DragEnter and DragLeave/Drop
    GuestAddr entered_data = 0;  // the AddRef'd IDataObject (0: entered with NULL)
};

struct HelperState {
    std::mutex mutex;
    std::unordered_map<GuestAddr, HelperObject> objects;  // keyed by identity A
    // Data objects this process initialized whose context no DragEnter has
    // taken yet: DragEnter takes it instead of reading "DragContext" and
    // "DragImageBits" back (measured: cache_enter1 / cache_enter2,
    // dth_other_object_enter -- process-wide, per data object).
    std::set<GuestAddr> pending_contexts;
    std::map<std::u16string, u32, std::less<>> formats;
};

HelperState& state_of(ComCoreManager& mgr) {
    static std::mutex slot_mutex;
    std::lock_guard lock(slot_mutex);
    auto& slot = mgr.drag_drop_helper_state_slot();
    if (!slot) slot = std::make_shared<HelperState>();
    return *std::static_pointer_cast<HelperState>(slot);
}

struct MethodRow {
    DragDropHelperInterface iface;
    std::string_view export_name;
    u32 slot;
    u32 stdcall_bytes;
};
constexpr MethodRow kMethods[] = {
    {DragDropHelperInterface::SourceHelper, "Vitreo_DragDropHelper_Source_QueryInterface", 0, 12},
    {DragDropHelperInterface::SourceHelper, "Vitreo_DragDropHelper_Source_AddRef", 1, 4},
    {DragDropHelperInterface::SourceHelper, "Vitreo_DragDropHelper_Source_Release", 2, 4},
    {DragDropHelperInterface::SourceHelper, "Vitreo_DragDropHelper_Source_InitializeFromBitmap", 3, 12},
    {DragDropHelperInterface::SourceHelper, "Vitreo_DragDropHelper_Source_InitializeFromWindow", 4, 16},
    {DragDropHelperInterface::SourceHelper, "Vitreo_DragDropHelper_Source_SetFlags", 5, 8},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_QueryInterface", 0, 12},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_AddRef", 1, 4},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_Release", 2, 4},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_DragEnter", 3, 20},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_DragLeave", 4, 4},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_DragOver", 5, 12},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_Drop", 6, 16},
    {DragDropHelperInterface::TargetHelper, "Vitreo_DragDropHelper_Target_Show", 7, 8},
    {DragDropHelperInterface::InitializeWithWindow, "Vitreo_DragDropHelper_Window_QueryInterface", 0, 12},
    {DragDropHelperInterface::InitializeWithWindow, "Vitreo_DragDropHelper_Window_AddRef", 1, 4},
    {DragDropHelperInterface::InitializeWithWindow, "Vitreo_DragDropHelper_Window_Release", 2, 4},
    {DragDropHelperInterface::InitializeWithWindow, "Vitreo_DragDropHelper_Window_Initialize", 3, 8},
};
constexpr usize kInterfaces = 3;
constexpr usize kVtableSlots = std::size(kMethods);

/// Guest scratch memory for one call's FORMATETC / STGMEDIUM / strings.
class Scratch {
public:
    Scratch(ComCoreManager& mgr, u64 size) : m_mgr(mgr), m_addr(mgr.co_task_mem_alloc_guest(size)) {}
    ~Scratch() { if (m_addr != 0) m_mgr.co_task_mem_free_guest(m_addr); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    [[nodiscard]] GuestAddr addr() const noexcept { return m_addr; }
    [[nodiscard]] bool ok() const noexcept { return m_addr != 0; }

private:
    ComCoreManager& m_mgr;
    GuestAddr m_addr;
};

GuestAddr pointer_size(Marshaler& m) { return m.cpu_is_64bit() ? 8u : 4u; }

/// The object's identity A from any of its three interface pointers.
std::optional<GuestAddr> identity_of(HelperState& st, Marshaler& m, GuestAddr self,
                                     DragDropHelperInterface iface) {
    const GuestAddr base = self - static_cast<GuestAddr>(iface) * pointer_size(m);
    if (!st.objects.contains(base)) return std::nullopt;
    return base;
}

u32 clipboard_format(ComCoreManager& mgr, Marshaler& m, HelperState& st, std::u16string_view name) {
    {
        std::lock_guard lock(st.mutex);
        if (auto it = st.formats.find(name); it != st.formats.end()) return it->second;
    }
    Scratch text(mgr, (name.size() + 1) * 2);
    if (!text.ok()) return 0;
    for (usize i = 0; i < name.size(); ++i) (void)m.write_u16(text.addr() + i * 2, name[i]);
    (void)m.write_u16(text.addr() + name.size() * 2, 0);
    const u32 cf = static_cast<u32>(
        mgr.call_guest_export(m, "user32.dll", "RegisterClipboardFormatW", {text.addr()}));
    if (cf != 0) {
        std::lock_guard lock(st.mutex);
        st.formats.emplace(std::u16string(name), cf);
    }
    return cf;
}

/// FORMATETC {cf, ptd NULL, DVASPECT_CONTENT, lindex -1, tymed} at @p at.
void write_formatetc(Marshaler& m, GuestAddr at, u32 cf, u32 tymed) {
    const GuestAddr p = pointer_size(m);
    (void)m.write_u32(at, cf & 0xFFFFu);  // CLIPFORMAT + padding
    (void)m.write_ptr(at + p, 0);
    (void)m.write_u32(at + 2 * p, DVASPECT_CONTENT);
    (void)m.write_u32(at + 2 * p + 4, 0xFFFFFFFFu);
    (void)m.write_u32(at + 2 * p + 8, tymed);
    if (p == 8) (void)m.write_u32(at + 28, 0);
}
constexpr GuestAddr kFormatEtcBytes = 32;  // both bitnesses fit
constexpr GuestAddr kStgMediumBytes = 24;

u32 global_from_bytes(ComCoreManager& mgr, Marshaler& m, const std::vector<u8>& bytes, GuestAddr& out) {
    out = static_cast<GuestAddr>(
        mgr.call_guest_export(m, "kernel32.dll", "GlobalAlloc", {GMEM_MOVEABLE, bytes.size()}));
    if (out == 0) return kE_OUTOFMEMORY;
    const GuestAddr p = static_cast<GuestAddr>(
        mgr.call_guest_export(m, "kernel32.dll", "GlobalLock", {out}));
    if (p == 0 || (!bytes.empty() &&
                   m.memory().write_bytes(p, reinterpret_cast<const Byte*>(bytes.data()),
                                          bytes.size()).is_err())) {
        if (p != 0) (void)mgr.call_guest_export(m, "kernel32.dll", "GlobalUnlock", {out});
        (void)mgr.call_guest_export(m, "kernel32.dll", "GlobalFree", {out});
        out = 0;
        return kE_OUTOFMEMORY;
    }
    (void)mgr.call_guest_export(m, "kernel32.dll", "GlobalUnlock", {out});
    return kS_OK;
}

/// IDataObject::SetData(fmt, medium, fRelease = TRUE). On failure the medium
/// stays the caller's and is released here.
u32 set_data(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr data,
             std::u16string_view name, u32 tymed, GuestAddr handle) {
    const u32 cf = clipboard_format(mgr, m, st, name);
    Scratch block(mgr, kFormatEtcBytes + kStgMediumBytes);
    if (cf == 0 || !block.ok()) {
        if (tymed == TYMED_HGLOBAL) (void)mgr.call_guest_export(m, "kernel32.dll", "GlobalFree", {handle});
        else mgr.guest_iunknown_release(m, handle);
        return kE_OUTOFMEMORY;
    }
    const GuestAddr fmt = block.addr();
    const GuestAddr med = block.addr() + kFormatEtcBytes;
    const GuestAddr p = pointer_size(m);
    write_formatetc(m, fmt, cf, tymed);
    (void)m.write_u32(med, tymed);
    if (p == 8) (void)m.write_u32(med + 4, 0);
    (void)m.write_ptr(med + p, handle);
    (void)m.write_ptr(med + 2 * p, 0);
    const u64 args[4] = {data, fmt, med, 1};
    const u32 hr = mgr.call_guest_slot(m, data, kSetData, args, 4);
    if ((hr & 0x80000000u) != 0) {
        if (tymed == TYMED_HGLOBAL) (void)mgr.call_guest_export(m, "kernel32.dll", "GlobalFree", {handle});
        else mgr.guest_iunknown_release(m, handle);
    }
    return hr;
}

u32 set_data_bytes(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr data,
                   std::u16string_view name, const std::vector<u8>& bytes) {
    GuestAddr hg = 0;
    if (const u32 hr = global_from_bytes(mgr, m, bytes, hg); hr != kS_OK) return hr;
    return set_data(mgr, m, st, data, name, TYMED_HGLOBAL, hg);
}

u32 set_data_dword(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr data,
                   std::u16string_view name, u32 value) {
    std::vector<u8> bytes(4);
    std::memcpy(bytes.data(), &value, 4);
    return set_data_bytes(mgr, m, st, data, name, bytes);
}

/// IDataObject::GetData; a returned medium is released (ReleaseStgMedium).
u32 get_data(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr data,
             std::u16string_view name, u32 tymed) {
    const u32 cf = clipboard_format(mgr, m, st, name);
    Scratch block(mgr, kFormatEtcBytes + kStgMediumBytes);
    if (cf == 0 || !block.ok()) return kE_OUTOFMEMORY;
    const GuestAddr fmt = block.addr();
    const GuestAddr med = block.addr() + kFormatEtcBytes;
    write_formatetc(m, fmt, cf, tymed);
    const u8 zeros[kStgMediumBytes] = {};
    (void)m.memory().write_bytes(med, reinterpret_cast<const Byte*>(zeros), sizeof(zeros));
    const u64 args[3] = {data, fmt, med};
    const u32 hr = mgr.call_guest_slot(m, data, kGetData, args, 3);
    if ((hr & 0x80000000u) == 0) {
        (void)mgr.call_guest_export(m, "ole32.dll", "ReleaseStgMedium", {med});
    }
    return hr;
}

/// The cx*cy bottom-up 32bpp pixels of @p hbmp drawn at the image's top-left
/// (measured: ifb_size_smaller/larger_than_bitmap, ifb_ddb, ifb_mono,
/// ifb_dib24), then transformed by drag_image_pixel. A bitmap that cannot
/// be selected into a memory DC (NULL, not a bitmap, or selected into
/// another DC: ifb_null_hbmp, ifb_bogus_hbmp, ifb_selected_bitmap) leaves
/// every pixel 0, and the call still succeeds.
u32 render_pixels(ComCoreManager& mgr, Marshaler& m, u64 hbmp, i32 cx, i32 cy, u32 key,
                  std::vector<u8>& pixels) {
    const usize count = static_cast<usize>(cx) * static_cast<usize>(cy);
    pixels.assign(count * 4, 0);
    if (hbmp == 0 || count == 0) return kS_OK;
    const u64 src_dc = mgr.call_guest_export(m, "gdi32.dll", "CreateCompatibleDC", {0});
    if (src_dc == 0) return kE_OUTOFMEMORY;
    const u64 old_src = mgr.call_guest_export(m, "gdi32.dll", "SelectObject", {src_dc, hbmp});
    if (old_src == 0) {
        (void)mgr.call_guest_export(m, "gdi32.dll", "DeleteDC", {src_dc});
        return kS_OK;
    }
    u32 hr = kE_OUTOFMEMORY;
    Scratch info(mgr, 40 + 8);
    if (info.ok()) {
        // BITMAPINFOHEADER: bottom-up 32bpp BI_RGB, the stored row order.
        const u32 header[10] = {40, static_cast<u32>(cx), static_cast<u32>(cy), 1u | (32u << 16),
                                0, 0, 0, 0, 0, 0};
        (void)m.memory().write_bytes(info.addr(), reinterpret_cast<const Byte*>(header), 40);
        const GuestAddr bits_out = info.addr() + 40;
        (void)m.write_ptr(bits_out, 0);
        const u64 dib = mgr.call_guest_export(m, "gdi32.dll", "CreateDIBSection",
                                              {0, info.addr(), 0, bits_out, 0, 0});
        const GuestAddr bits = static_cast<GuestAddr>(m.read_ptr(bits_out).value_or(0));
        if (dib != 0 && bits != 0) {
            const u64 dst_dc = mgr.call_guest_export(m, "gdi32.dll", "CreateCompatibleDC", {0});
            if (dst_dc != 0) {
                const u64 old_dst = mgr.call_guest_export(m, "gdi32.dll", "SelectObject", {dst_dc, dib});
                (void)mgr.call_guest_export(m, "gdi32.dll", "BitBlt",
                                            {dst_dc, 0, 0, static_cast<u64>(cx), static_cast<u64>(cy),
                                             src_dc, 0, 0, SRCCOPY});
                (void)mgr.call_guest_export(m, "gdi32.dll", "GdiFlush", {});
                if (m.memory().read_bytes(bits, reinterpret_cast<Byte*>(pixels.data()),
                                          pixels.size()).is_ok()) {
                    hr = kS_OK;
                } else {
                    std::fill(pixels.begin(), pixels.end(), u8{0});
                }
                if (old_dst != 0) (void)mgr.call_guest_export(m, "gdi32.dll", "SelectObject", {dst_dc, old_dst});
                (void)mgr.call_guest_export(m, "gdi32.dll", "DeleteDC", {dst_dc});
            }
        }
        if (dib != 0) (void)mgr.call_guest_export(m, "gdi32.dll", "DeleteObject", {dib});
    }
    (void)mgr.call_guest_export(m, "gdi32.dll", "SelectObject", {src_dc, old_src});
    (void)mgr.call_guest_export(m, "gdi32.dll", "DeleteDC", {src_dc});
    if (hr != kS_OK) return hr;
    for (usize i = 0; i < count; ++i) {
        u32 px = 0;
        std::memcpy(&px, pixels.data() + i * 4, 4);
        px = drag_image_pixel(px, key);
        std::memcpy(pixels.data() + i * 4, &px, 4);
    }
    return kS_OK;
}

struct DragImage {
    i32 cx = 0, cy = 0, x = 0, y = 0;
    u64 hbmp = 0;
    u32 key = kClrNone;
};

/// "DragImageBits", "DragContext" and (with flags) "DragSourceHelperFlags",
/// in that order; the first failing SetData's HRESULT is returned
/// (ifb_setdata_fails, ifb_context_setdata_fails, ifb_flags_setdata_fails).
u32 store_image(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr data,
                const DragImage& image, u32 flags) {
    const i32 w = image.cx > 0 && image.cy > 0 ? image.cx : 0;
    const i32 h = image.cx > 0 && image.cy > 0 ? image.cy : 0;
    if (static_cast<u64>(w) * static_cast<u64>(h) > (0x7FFFFFFFull - 24) / 4) return kE_OUTOFMEMORY;
    std::vector<u8> pixels;
    if (const u32 hr = render_pixels(mgr, m, image.hbmp, w, h, image.key, pixels); hr != kS_OK) {
        return hr;
    }
    std::vector<u8> bits(24 + pixels.size());
    const u32 header[6] = {static_cast<u32>(image.cx), static_cast<u32>(image.cy),
                           static_cast<u32>(image.x), static_cast<u32>(image.y),
                           static_cast<u32>(image.hbmp), image.key};
    std::memcpy(bits.data(), header, sizeof(header));
    if (!pixels.empty()) std::memcpy(bits.data() + 24, pixels.data(), pixels.size());
    if (const u32 hr = set_data_bytes(mgr, m, st, data, kDragImageBits, bits); (hr & 0x80000000u) != 0) {
        return hr;
    }

    const u32 context[4] = {0, image.hbmp != 0 ? 1u : 0u, 0, 0};
    std::vector<u8> context_bytes(sizeof(context));
    std::memcpy(context_bytes.data(), context, sizeof(context));
    GuestAddr hg = 0;
    if (const u32 hr = global_from_bytes(mgr, m, context_bytes, hg); hr != kS_OK) return hr;
    Scratch out(mgr, 8);
    if (!out.ok()) {
        (void)mgr.call_guest_export(m, "kernel32.dll", "GlobalFree", {hg});
        return kE_OUTOFMEMORY;
    }
    (void)m.write_ptr(out.addr(), 0);
    const u32 stream_hr = static_cast<u32>(
        mgr.call_guest_export(m, "ole32.dll", "CreateStreamOnHGlobal", {hg, 1, out.addr()}));
    const GuestAddr stream = static_cast<GuestAddr>(m.read_ptr(out.addr()).value_or(0));
    if ((stream_hr & 0x80000000u) != 0 || stream == 0) {
        (void)mgr.call_guest_export(m, "kernel32.dll", "GlobalFree", {hg});
        return (stream_hr & 0x80000000u) != 0 ? stream_hr : kE_OUTOFMEMORY;
    }
    if (const u32 hr = set_data(mgr, m, st, data, kDragContext, TYMED_ISTREAM, stream);
        (hr & 0x80000000u) != 0) {
        return hr;
    }
    if (flags != 0) {
        if (const u32 hr = set_data_dword(mgr, m, st, data, kDragSourceHelperFlags, flags);
            (hr & 0x80000000u) != 0) {
            return hr;
        }
    }
    std::lock_guard lock(st.mutex);
    st.pending_contexts.insert(data);
    return kS_OK;
}

u32 object_flags(HelperState& st, GuestAddr base) {
    std::lock_guard lock(st.mutex);
    auto it = st.objects.find(base);
    return it != st.objects.end() ? it->second.flags : 0;
}

// HRESULT InitializeFromBitmap(LPSHDRAGIMAGE pshdi, IDataObject*)
u32 initialize_from_bitmap(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr base) {
    const GuestAddr shdi = m.arg_ptr(1);
    const GuestAddr data = m.arg_ptr(2);
    if (shdi == 0 || data == 0) return kE_INVALIDARG;  // ifb_null_shdi / _dobj / _both
    // SHDRAGIMAGE (pshpack8): SIZE, POINT, HBITMAP, COLORREF.
    const GuestAddr p = pointer_size(m);
    DragImage image;
    image.cx = static_cast<i32>(m.read_u32(shdi).value_or(0));
    image.cy = static_cast<i32>(m.read_u32(shdi + 4).value_or(0));
    image.x = static_cast<i32>(m.read_u32(shdi + 8).value_or(0));
    image.y = static_cast<i32>(m.read_u32(shdi + 12).value_or(0));
    image.hbmp = m.read_ptr(shdi + 16).value_or(0);
    image.key = m.read_u32(shdi + 16 + p).value_or(kClrNone);
    if (image.cx <= 0 || image.cy <= 0) return kE_FAIL;  // ifb_zero_size, ifb_negative_size
    return store_image(mgr, m, st, data, image, object_flags(st, base));
}

// HRESULT InitializeFromWindow(HWND, POINT* ppt, IDataObject*)
u32 initialize_from_window(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr base) {
    const u64 hwnd = m.arg_ptr(1);
    (void)m.arg_ptr(2);  // ppt: unused (ifw_answer vs ifw_answer_null_pt)
    const GuestAddr data = m.arg_ptr(3);
    if (data == 0) return kE_INVALIDARG;  // ifw_null_dobj: no message is sent
    const GuestAddr p = pointer_size(m);
    const GuestAddr shdi_bytes = 16 + 2 * p;
    Scratch shdi(mgr, shdi_bytes + (kDiGetDragImage.size() + 1) * 2);
    if (!shdi.ok()) return kE_OUTOFMEMORY;
    const u8 zeros[32] = {};
    (void)m.memory().write_bytes(shdi.addr(), reinterpret_cast<const Byte*>(zeros), shdi_bytes);
    u64 answered = 0;
    bool valid_window = hwnd == 0;
    if (hwnd != 0) {
        valid_window = mgr.call_guest_export(m, "user32.dll", "IsWindow", {hwnd}) != 0;
        const GuestAddr name = shdi.addr() + shdi_bytes;
        for (usize i = 0; i < kDiGetDragImage.size(); ++i) {
            (void)m.write_u16(name + i * 2, kDiGetDragImage[i]);
        }
        (void)m.write_u16(name + kDiGetDragImage.size() * 2, 0);
        const u64 msg = mgr.call_guest_export(m, "user32.dll", "RegisterWindowMessageW", {name});
        // wParam 0, lParam the zeroed SHDRAGIMAGE (measured: wnd DI_GETDRAGIMAGE).
        if (msg != 0) {
            answered = mgr.call_guest_export(m, "user32.dll", "SendMessageW", {hwnd, msg, 0, shdi.addr()});
            if (p == 4) answered &= 0xFFFFFFFFu;
        }
    }
    DragImage image;
    image.cx = static_cast<i32>(m.read_u32(shdi.addr()).value_or(0));
    image.cy = static_cast<i32>(m.read_u32(shdi.addr() + 4).value_or(0));
    image.x = static_cast<i32>(m.read_u32(shdi.addr() + 8).value_or(0));
    image.y = static_cast<i32>(m.read_u32(shdi.addr() + 12).value_or(0));
    image.hbmp = m.read_ptr(shdi.addr() + 16).value_or(0);
    image.key = m.read_u32(shdi.addr() + 16 + p).value_or(0);
    if (answered == 0) {
        // No window image: "UsingDefaultDragImage" (its failure is ignored:
        // ifw_default_setdata_fails), then a blank 96x96 canvas with the
        // window's bitmap, if it filled one in anyway, drawn at its top-left
        // (ifw_no_answer, ifw_false_with_image, ifw_null_hwnd). A handle
        // that is not a window gives an empty image (ifw_bogus_hwnd).
        (void)set_data_dword(mgr, m, st, data, kUsingDefaultDragImage, 1);
        const i32 size = valid_window ? kDefaultImageSize : 0;
        image.cx = image.cy = size;
        image.x = valid_window ? kDefaultOffsetX : 0;
        image.y = valid_window ? kDefaultOffsetY : 0;
        image.key = kClrNone;
    }
    // An answered message is taken as filled in, even an empty image
    // (ifw_true_without_image); the window keeps its bitmap.
    return store_image(mgr, m, st, data, image, object_flags(st, base));
}

void report_drag_window() {
    unimplemented_once("IDropTargetHelper: drag-image window (no drag loop; "
                       "IsShowingLayered/DragWindow are not set)");
}

void description_reads(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr data) {
    for (const auto name : kDescriptionReads) (void)get_data(mgr, m, st, data, name, TYMED_HGLOBAL);
}

// HRESULT DragEnter(HWND hwndTarget, IDataObject*, POINT* ppt, DWORD dwEffect)
u32 drag_enter(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr base) {
    (void)m.arg_ptr(1);
    const GuestAddr data = m.arg_ptr(2);
    const GuestAddr ppt = m.arg_ptr(3);
    (void)m.arg32(4);
    if (ppt == 0) return kE_INVALIDARG;  // dth_enter_null_pt, dth_enter_null_both
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(base);
        if (it == st.objects.end()) return kE_INVALIDARG;
        if (it->second.entered) return kS_OK;  // cache_enter_nested: no reads, no AddRef
        if (data == 0) return kS_OK;           // dth_enter_null_dobj
        it->second.entered = true;
        it->second.entered_data = data;
    }
    (void)mgr.guest_iunknown_addref(m, data);
    for (const auto name : kEnterReads) (void)get_data(mgr, m, st, data, name, TYMED_HGLOBAL);
    bool cached = false;
    {
        std::lock_guard lock(st.mutex);
        cached = st.pending_contexts.erase(data) != 0;
    }
    if (!cached) {
        // dth_enter_empty / ctx_only_enter: the GetData failure is the result;
        // the object stays entered (DragLeave still writes the data object).
        if (const u32 hr = get_data(mgr, m, st, data, kDragContext, TYMED_ISTREAM);
            (hr & 0x80000000u) != 0) {
            return hr;
        }
        if (const u32 hr = get_data(mgr, m, st, data, kDragImageBits, TYMED_HGLOBAL);
            (hr & 0x80000000u) != 0) {
            return hr;
        }
    }
    report_drag_window();
    description_reads(mgr, m, st, data);
    return kS_OK;
}

// HRESULT DragOver(POINT* ppt, DWORD dwEffect)
u32 drag_over(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr base) {
    const GuestAddr ppt = m.arg_ptr(1);
    (void)m.arg32(2);
    if (ppt == 0) return kE_INVALIDARG;  // dth_over_null_pt
    GuestAddr data = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(base);
        if (it != st.objects.end() && it->second.entered) data = it->second.entered_data;
    }
    if (data != 0) description_reads(mgr, m, st, data);
    return kS_OK;
}

/// DragLeave and Drop: the entered data object gets "IsShowingLayered" = 0
/// and "IsShowingText" = 0 and is released; Drop's own arguments are not
/// used (dth_drop_entered_null_dobj / _null_pt / dth_drop_other_dobj).
u32 leave(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr base) {
    GuestAddr data = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(base);
        if (it == st.objects.end() || !it->second.entered) return kS_OK;
        data = it->second.entered_data;
        it->second.entered = false;
        it->second.entered_data = 0;
    }
    if (data == 0) return kS_OK;
    (void)set_data_dword(mgr, m, st, data, kIsShowingLayered, 0);
    (void)set_data_dword(mgr, m, st, data, kIsShowingText, 0);
    mgr.guest_iunknown_release(m, data);
    return kS_OK;
}

u32 query_interface(Marshaler& m, HelperState& st, GuestAddr base) {
    const GuestAddr riid = m.arg_ptr(1);
    const GuestAddr ppv = m.arg_ptr(2);
    if (ppv == 0) return kE_POINTER;  // qi_null_ppv
    std::optional<Guid> iid;
    if (riid != 0) {
        if (auto read = m.read_struct<Guid>(riid); read.is_ok()) iid = read.value();
    }
    if (!iid) {
        (void)m.write_ptr(ppv, 0);
        return kE_INVALIDARG;
    }
    const GuestAddr p = pointer_size(m);
    GuestAddr out = 0;
    if (guid_equal(*iid, kIID_IUnknown) || guid_equal(*iid, to_guid(IID_IDragSourceHelper)) ||
        guid_equal(*iid, to_guid(IID_IDragSourceHelper2))) {
        out = base;
    } else if (guid_equal(*iid, to_guid(IID_IDropTargetHelper))) {
        out = base + p;
    } else if (guid_equal(*iid, to_guid(IID_IInitializeWithWindow))) {
        out = base + 2 * p;
    }
    if (out == 0) {
        (void)m.write_ptr(ppv, 0);
        return kE_NOINTERFACE;
    }
    {
        std::lock_guard lock(st.mutex);
        ++st.objects[base].refs;
    }
    (void)m.write_ptr(ppv, out);
    return kS_OK;
}

u32 add_ref(HelperState& st, GuestAddr base) {
    std::lock_guard lock(st.mutex);
    return ++st.objects[base].refs;
}

u32 release(ComCoreManager& mgr, Marshaler& m, HelperState& st, GuestAddr base) {
    u32 refs = 0;
    GuestAddr held = 0;
    {
        std::lock_guard lock(st.mutex);
        auto it = st.objects.find(base);
        if (it == st.objects.end()) return 0;
        refs = it->second.refs > 0 ? --it->second.refs : 0;
        if (refs != 0) return refs;
        held = it->second.entered ? it->second.entered_data : 0;
        st.objects.erase(it);
    }
    if (held != 0) mgr.guest_iunknown_release(m, held);
    mgr.co_task_mem_free_guest(base);
    return 0;
}

} // namespace

u32 drag_image_pixel(u32 bgra, u32 color_key) {
    const u32 r = (bgra >> 16) & 0xFFu, g = (bgra >> 8) & 0xFFu, b = bgra & 0xFFu;
    const u32 rgb = bgra & 0x00FFFFFFu;
    if (color_key != kClrNone && (r | (g << 8) | (b << 16)) == color_key) return 0;
    u32 a = bgra >> 24;
    if (a == 0) {
        if (rgb == 0) return 0;
        a = 0xFF;
    }
    const u32 a2 = a * 3 / 4;
    const auto scale = [a2](u32 c) { return (c * a2 + 255u) >> 8; };
    return (a2 << 24) | (scale(r) << 16) | (scale(g) << 8) | scale(b);
}

bool drag_drop_helper_is_clsid(const Guid& clsid) {
    return guid_equal(clsid, to_guid(CLSID_DragDropHelper));
}

u32 drag_drop_helper_co_create_instance(ComCoreManager& mgr, Marshaler& m, const Guid& clsid,
                                        const Guid& iid, GuestAddr outer, GuestAddr ppv,
                                        bool& claimed) {
    claimed = drag_drop_helper_is_clsid(clsid);
    if (!claimed) return kE_NOINTERFACE;
    if (outer != 0) return kCLASS_E_NOAGGREGATION;  // create_aggregated_*
    const GuestAddr p = pointer_size(m);
    GuestAddr offset = 0;
    if (guid_equal(iid, kIID_IUnknown) || guid_equal(iid, to_guid(IID_IDragSourceHelper)) ||
        guid_equal(iid, to_guid(IID_IDragSourceHelper2))) {
        offset = 0;
    } else if (guid_equal(iid, to_guid(IID_IDropTargetHelper))) {
        offset = p;
    } else if (guid_equal(iid, to_guid(IID_IInitializeWithWindow))) {
        offset = 2 * p;
    } else {
        return kE_NOINTERFACE;  // create_idroptarget
    }
    ThunkRegistry* thunks = mgr.thunk_registry();
    if (thunks == nullptr) return kE_OUTOFMEMORY;
    // [A][B][C] interface pointers, then the three vtables.
    const GuestAddr base = mgr.co_task_mem_alloc_guest((kInterfaces + kVtableSlots) * p);
    if (base == 0) return kE_OUTOFMEMORY;
    GuestAddr vtable = base + kInterfaces * p;
    for (usize i = 0; i < kInterfaces; ++i) {
        (void)m.write_ptr(base + i * p, vtable);
        for (const auto& row : kMethods) {
            if (static_cast<usize>(row.iface) != i) continue;
            auto fn = thunks->get_thunk_address("ole32.dll", row.export_name);
            if (fn.is_err()) {
                mgr.co_task_mem_free_guest(base);
                return kE_OUTOFMEMORY;
            }
            (void)m.write_ptr(vtable + row.slot * p, fn.value());
        }
        for (const auto& row : kMethods) {
            if (static_cast<usize>(row.iface) == i) vtable += p;
        }
    }
    HelperState& st = state_of(mgr);
    {
        std::lock_guard lock(st.mutex);
        st.objects[base] = HelperObject{};
    }
    if (m.write_ptr(ppv, base + offset).is_err()) {
        std::lock_guard lock(st.mutex);
        st.objects.erase(base);
        mgr.co_task_mem_free_guest(base);
        return kE_INVALIDARG;
    }
    return kS_OK;
}

u32 drag_drop_helper_method(ComCoreManager& mgr, Marshaler& m, DragDropHelperInterface iface,
                            u32 slot) {
    HelperState& st = state_of(mgr);
    const GuestAddr self = m.arg_ptr(0);
    std::optional<GuestAddr> base;
    {
        std::lock_guard lock(st.mutex);
        base = identity_of(st, m, self, iface);
    }
    if (!base) return kE_INVALIDARG;
    switch (slot) {
    case 0: return query_interface(m, st, *base);
    case 1: return add_ref(st, *base);
    case 2: return release(mgr, m, st, *base);
    default: break;
    }
    switch (iface) {
    case DragDropHelperInterface::SourceHelper:
        if (slot == 3) return initialize_from_bitmap(mgr, m, st, *base);
        if (slot == 4) return initialize_from_window(mgr, m, st, *base);
        if (slot == 5) {  // SetFlags: any value is accepted (setflags_*)
            std::lock_guard lock(st.mutex);
            st.objects[*base].flags = m.arg32(1);
            return kS_OK;
        }
        break;
    case DragDropHelperInterface::TargetHelper:
        if (slot == 3) return drag_enter(mgr, m, st, *base);
        if (slot == 4) return leave(mgr, m, st, *base);
        if (slot == 5) return drag_over(mgr, m, st, *base);
        if (slot == 6) {
            (void)m.arg_ptr(1); (void)m.arg_ptr(2); (void)m.arg32(3);
            return leave(mgr, m, st, *base);
        }
        if (slot == 7) {  // Show: S_OK in every state (dth_show_*)
            (void)m.arg32(1);
            report_drag_window();
            return kS_OK;
        }
        break;
    case DragDropHelperInterface::InitializeWithWindow:
        if (slot == 3) {  // Initialize: S_OK for any HWND, even NULL or invalid (iww_init_*)
            std::lock_guard lock(st.mutex);
            st.objects[*base].owner = m.arg_ptr(1);
            return kS_OK;
        }
        break;
    }
    return kE_INVALIDARG;
}

void append_drag_drop_helper_thunks(DllExports& exports, ComCoreManager& mgr) {
    for (const auto& row : kMethods) {
        exports.entries.push_back(ExportEntry{
            std::string(row.export_name), 0,
            [&mgr, iface = row.iface, slot = row.slot](Marshaler& m) {
                m.set_return(drag_drop_helper_method(mgr, m, iface, slot));
            },
            static_cast<u16>(row.stdcall_bytes)});
    }
}

} // namespace vitreo::winapi::ole32

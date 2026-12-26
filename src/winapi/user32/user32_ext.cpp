// SPDX-License-Identifier: LGPL-2.1-only

/// @file user32_ext.cpp
/// @brief User32ExtManager: construction, the native-control procedure
///        registry and the helpers the user32 files share.
///
/// The manager's constructor, the queue of native window actions it drains,
/// and the free helpers declared in user32_internal.hpp (property keys,
/// AdjustWindowRect arithmetic, resource directory lookup, DIB to BMP).

#include "winapi/user32/classes/system_classes.hpp"
#include "winapi/user32/windows/nc_metrics.hpp"
#include "winapi/user32/user32_ext.hpp"
#include "winapi/user32/hooks/peer_win_events.hpp"
#include "winapi/user32/windows/window_publication.hpp"
#include "winapi/user32/ansi_text.hpp"
#include "winapi/user32/user32_internal.hpp"
#include "winapi/user32/windows/kbd_layout.hpp"
#include "winapi/common/display_device_identity.hpp"
#include "winapi/user32/painting/painting.hpp"
#include "winapi/user32/messages/message_loop.hpp"
#include "winapi/user32/messages/message_send.hpp"
#include "winapi/user32/messages/mouse_hit_routing.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/graphics/gdi32/gdi32.hpp"
#include "graphics/contracts/backend_device.hpp"
#include "windowing/model/hwnd_manager.hpp"
#include "windowing/model/diag_flags.hpp"
#include "ipc/ipc_gate.hpp"
#include "ipc/hwnd_registry.hpp"
#include "winapi/kernel32/memory/remote_memory.hpp"
#include "windowing/resources/dialog_template.hpp"
#include "windowing/resources/resource_walker.hpp"
#include "winapi/user32/classes/window_class.hpp"
#include "winapi/user32/windows/window.hpp"
#include "winapi/user32/dialogs/dialog.hpp"
#include "winapi/user32/windows/show_window.hpp"
#include "winapi/user32/resources/resources.hpp"
#include "core/pe/parser/pe_structures.hpp"
#include "vitreo/result.hpp"
#include "vitreo/case_fold.hpp"
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string_view>
#include <cstdlib>

#include <array>
#include <shared_mutex>
#include <atomic>
#include <cctype>
#include <optional>
#include <vector>

#include <utility>

namespace vitreo::winapi::inline user32 {

bool diag_logs_enabled() noexcept {
    static const bool enabled = (std::getenv("VITREO_ENABLE_DIAG_LOGS") != nullptr);
    return enabled;
}

// Dialog children keep WindowData::wndproc == 0 to mean "host/Cocoa control
// proc" (not a guest function). GetWindowLong(GWL_WNDPROC) for a system class
// (ListBox, Edit, …) returns the corresponding Def*Proc. CallWindowProc of
// that value must still dispatch the control message; returning 0 makes
// CallWindowProc a no-op.
// kNativeControlWndProc lives in user32_internal.hpp.

[[nodiscard]] bool is_native_host_control(
    const windowing::WindowData& win) noexcept {
    if (win.wndproc != 0) {
        return false;
    }
    // Native class identity is independent of the caller's ASCII spelling.
    // Windows native_control_case_probe{32,64} also checks that Unicode
    // lookalikes (dotless i / long s) do not alias these ASCII class names.
    static constexpr std::wstring_view classes[] = {
        L"Button", L"Edit", L"Static", L"ListBox", L"ComboBox", L"ScrollBar",
        L"SysListView32", L"SysTreeView32", L"SysTabControl32", L"msctls_progress32",
        L"msctls_trackbar32", L"RichEdit20A", L"RichEdit20W", L"RichEdit50W", L"RICHEDIT", L"SysLink",
        L"ComboBoxEx32", L"SysHeader32"
    };
    const auto fold = [](wchar_t ch) {
        return ch >= L'A' && ch <= L'Z' ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
    };
    const std::wstring_view name(win.class_name);
    for (const auto candidate : classes) {
        if (name.size() != candidate.size()) continue;
        bool same = true;
        for (usize i = 0; i < name.size(); ++i) {
            if (fold(name[i]) != fold(candidate[i])) { same = false; break; }
        }
        if (same) return true;
    }
    return false;
}

namespace {
/// Set once while user32's thunks are registered; read from guest threads.
std::atomic<u64> g_native_control_wndproc{0};

/// set_module_native_class() records: lowercase class name -> procedure.
/// Written on DLL load/unload, read on every native-control dispatch.
std::shared_mutex g_module_native_classes_mutex;
std::vector<std::pair<std::wstring, u64>> g_module_native_classes;

[[nodiscard]] u64 module_native_class_proc(std::wstring_view class_name) {
    const std::wstring key = ascii_to_lower(class_name);
    std::shared_lock lock(g_module_native_classes_mutex);
    for (const auto& [name, proc] : g_module_native_classes) {
        if (name == key) return proc;
    }
    return 0;
}
} // namespace

void set_module_native_class(std::wstring_view class_name, u64 proc) {
    const std::wstring key = ascii_to_lower(class_name);
    std::unique_lock lock(g_module_native_classes_mutex);
    for (auto& entry : g_module_native_classes) {
        if (entry.first == key) { entry.second = proc; return; }
    }
    g_module_native_classes.emplace_back(key, proc);
}

void clear_module_native_class(std::wstring_view class_name) {
    const std::wstring key = ascii_to_lower(class_name);
    std::unique_lock lock(g_module_native_classes_mutex);
    std::erase_if(g_module_native_classes,
                  [&](const auto& entry) { return entry.first == key; });
}

bool is_self_drawn_control_class(std::wstring_view cls) noexcept {
    for (const wchar_t* name : {L"SysHeader32", L"msctls_statusbar32", L"ReBarWindow32", L"ToolbarWindow32",
                                L"msctls_trackbar32",
                                L"SysTabControl32", L"SysTreeView32", L"RICHEDIT50W", L"RichEdit20W",
                                L"RichEdit20A", L"RICHEDIT", L"ListBox"}) {
        if (ascii_iequals(cls, name)) return true;
    }
    return false;
}

std::wstring module_native_class_name(u64 proc) {
    if (proc == 0) return {};
    std::shared_lock lock(g_module_native_classes_mutex);
    for (const auto& entry : g_module_native_classes) {
        if (entry.second == proc) return entry.first;
    }
    return {};
}

bool is_module_native_class_proc(u64 proc) noexcept {
    if (proc == 0) return false;
    std::shared_lock lock(g_module_native_classes_mutex);
    for (const auto& entry : g_module_native_classes) {
        if (entry.second == proc) return true;
    }
    return false;
}

void set_native_control_wndproc_address(u64 address) noexcept {
    g_native_control_wndproc.store(address, std::memory_order_release);
}

[[nodiscard]] u64 native_control_wndproc_address() noexcept {
    const u64 addr = g_native_control_wndproc.load(std::memory_order_acquire);
    return addr != 0 ? addr : kNativeControlWndProc;
}

namespace {
std::atomic<u64> g_predefined_dialog_thunk[2]{};
std::atomic<u64> g_predefined_dialog_export[2]{};
std::atomic<u64 (*)(bool)> g_predefined_dialog_resolver{nullptr};
}  // namespace

void set_predefined_dialog_wndproc_address(bool ansi, u64 address) noexcept {
    g_predefined_dialog_thunk[ansi ? 1 : 0].store(address, std::memory_order_release);
    g_predefined_dialog_export[ansi ? 1 : 0].store(0, std::memory_order_release);
}

void set_predefined_dialog_wndproc_resolver(u64 (*resolve)(bool ansi)) noexcept {
    g_predefined_dialog_resolver.store(resolve, std::memory_order_release);
    g_predefined_dialog_export[0].store(0, std::memory_order_release);
    g_predefined_dialog_export[1].store(0, std::memory_order_release);
}

[[nodiscard]] u64 predefined_dialog_wndproc_address(bool ansi) noexcept {
    const usize i = ansi ? 1 : 0;
    if (const u64 cached = g_predefined_dialog_export[i].load(std::memory_order_acquire)) return cached;
    if (auto* resolve = g_predefined_dialog_resolver.load(std::memory_order_acquire)) {
        if (const u64 address = resolve(ansi)) {
            g_predefined_dialog_export[i].store(address, std::memory_order_release);
            return address;
        }
    }
    return g_predefined_dialog_thunk[i].load(std::memory_order_acquire);
}

[[nodiscard]] bool is_predefined_dialog_wndproc(u64 proc) noexcept {
    if (proc == 0) return false;
    for (bool ansi : {false, true}) {
        if (proc == predefined_dialog_wndproc_address(ansi) ||
            proc == g_predefined_dialog_thunk[ansi ? 1 : 0].load(std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] u64 reported_wndproc(const windowing::WindowData& win) noexcept {
    if (win.is_dialog && win.wndproc == win.dlgproc) {
        if (const u64 proc = predefined_dialog_wndproc_address(!win.unicode)) return proc;
    }
    return effective_wndproc(win);
}

[[nodiscard]] u64 effective_wndproc(
    const windowing::WindowData& win) noexcept {
    if (win.wndproc != 0) {
        return win.wndproc;
    }
    // The comctl32 classes Vitreo draws itself (toolbar, status bar, rebar)
    // have a class procedure too: GWLP_WNDPROC is it from HCBT_CREATEWND on
    // (measured, comctl_wndproc_probe: nonzero at the hook, equal to
    // GCLP_WNDPROC, and CallWindowProc through it reaches the class). MFC
    // keeps it as the procedure CWnd::DefWindowProc forwards to; 0 sent every
    // TB_* of a CToolBar to DefWindowProc.
    if (is_self_drawn_control_class(win.class_name) && find_system_class(win.class_name)) {
        return system_class_wndproc(win.class_name, !win.unicode);
    }
    if (!is_native_host_control(win)) return 0;
    if (find_system_class(win.class_name)) {
        return system_class_wndproc(win.class_name, !win.unicode);
    }
    // A class a loaded DLL registers reports that DLL's procedure
    // (msftedit_lifecycle_probe window RICHEDIT50W wndproc_eq_RichEditWndProc).
    if (const u64 proc = module_native_class_proc(win.class_name)) return proc;
    return native_control_wndproc_address();
}

[[nodiscard]] bool is_native_control_wndproc(u64 proc) noexcept {
    // The bare constant stays recognised: a guest may still be holding one
    // handed out before the thunk address was known.
    return find_system_class_by_wndproc(proc) || proc == 0 || proc == kNativeControlWndProc ||
           proc == g_native_control_wndproc.load(std::memory_order_acquire) ||
           is_module_native_class_proc(proc);
}



void User32ExtManager::set_native_control_wndproc(u64 address) noexcept {
    set_native_control_wndproc_address(address);
}

void User32ExtManager::set_dialog_manager(DialogManager* mgr) {
    m_dialog_mgr = mgr;
    if (m_dialog_mgr != nullptr) {
        m_dialog_mgr->set_creation_hook(
            [this](windowing::HWND hwnd, u32 style) {
                return dispatch_cbt_create_hook(hwnd, style);
            });
    }
}


namespace {




static inline u16 read_u16_le(const u8* p) {
    return static_cast<u16>(p[0] | (static_cast<u16>(p[1]) << 8));
}

static inline u32 read_u32_le(const u8* p) {
    return static_cast<u32>(p[0] |
                            (static_cast<u32>(p[1]) << 8) |
                            (static_cast<u32>(p[2]) << 16) |
                            (static_cast<u32>(p[3]) << 24));
}


/// Screen position of the window's outer top-left (GetWindowRect origin).
static windowing::Point origin_to_desktop(windowing::HwndManager& mgr, windowing::HWND hwnd) {
    windowing::Point out{0, 0};
    windowing::HWND cur = hwnd;
    bool is_target = true;

    while (cur != windowing::HWND_DESKTOP && cur != windowing::NULL_HWND) {
        const auto* w = mgr.find(cur);
        if (!w) {
            break;
        }
        out.x += w->rect.left;
        out.y += w->rect.top;
        // A child rect is relative to its parent's client area, not the
        // parent's outer frame. Every ancestor above the target therefore
        // contributes its WM_NCCALCSIZE-derived client origin.
        if (!is_target) {
            out.x += w->client_offset.x;
            out.y += w->client_offset.y;
        }
        is_target = false;
        cur = w->parent;
    }
    return out;
}


} // namespace

[[nodiscard]] u64 user32_env_u64_or(const char* name, u64 fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) {
        return fallback;
    }
    char* end = nullptr;
    unsigned long long parsed = std::strtoull(v, &end, 10);
    if (end == v) {
        return fallback;
    }
    return static_cast<u64>(parsed);
}


// Reachable from user32_ext_registration.cpp, which is why these seven sit
// outside the anonymous namespace above rather than inside it with the rest of
// this file's helpers. Declared in user32_internal.hpp -- private to user32, not
// published. They keep their definitions here because each one still calls the
// file-local helpers immediately above (read_u16_le, origin_to_desktop, …); the
// header shares the declaration, not the implementation.

/// Expand a client RECT in guest memory to the window rect that would contain
/// it, shared by AdjustWindowRect and AdjustWindowRectEx.
///
/// The frame metrics match GetSystemMetrics and compute_nc_insets, so
/// CreateWindowEx of the adjusted outer size yields the client area the
/// caller passed. AdjustWindowRect and AdjustWindowRectEx both expand the
/// RECT by the non-client insets; leaving the RECT untouched makes the
/// frame consume part of the requested client.
///
/// @return false if the rect could not be read/written.
bool adjust_window_rect(GuestMemory& memory, GuestAddr rp, u32 style,
                               bool has_menu, u32 ex_style) {
    if (rp == 0) return false;

    i32 left   = static_cast<i32>(memory.read_u32(rp).value_or(0));
    i32 top    = static_cast<i32>(memory.read_u32(rp + 4).value_or(0));
    i32 right  = static_cast<i32>(memory.read_u32(rp + 8).value_or(0));
    i32 bottom = static_cast<i32>(memory.read_u32(rp + 12).value_or(0));

    const auto in = nc_metrics::insets(style, ex_style, has_menu, false);
    left -= in.left;
    top -= in.top;
    right += in.right;
    bottom += in.bottom;

    return memory.write_u32(rp,      static_cast<u32>(left)).is_ok() &&
           memory.write_u32(rp + 4,  static_cast<u32>(top)).is_ok() &&
           memory.write_u32(rp + 8,  static_cast<u32>(right)).is_ok() &&
           memory.write_u32(rp + 12, static_cast<u32>(bottom)).is_ok();
}

/// Shared translation behind MapVirtualKey{A,W,ExA,ExW}: the US layout
/// Vitreo reports (HKL 0x04090409), as measured on Windows (kbd_layout.hpp).
/// All four entry points return the same mapping. 0 for an invalid map type
/// (the thunks also set ERROR_INVALID_PARAMETER).
u32 map_virtual_key(u32 uCode, u32 uMapType) noexcept {
    u32 result = 0;
    (void)kbd_us::map_virtual_key(uCode, uMapType, result);
    return result;
}

std::wstring utf8_to_wstring(const std::string& s) {
    return ansi_text::text_from_utf8(s);
}

[[nodiscard]] Result<std::vector<u8>, capsule::VfsError> read_all_bytes(
    capsule::Vfs& vfs,
    std::string_view win_path
) {
    auto h = vfs.open(win_path,
                      capsule::AccessMode::Read,
                      capsule::ShareMode::Read,
                      capsule::CreationDisposition::OpenExisting);
    if (h.is_err()) {
        return Result<std::vector<u8>, capsule::VfsError>::err(h.error());
    }

    std::vector<u8> data;
    if (auto st = vfs.stat(win_path); st.is_ok()) {
        data.reserve(static_cast<usize>(st.value().size));
    }

    std::array<u8, 64 * 1024> buf{};
    for (;;) {
        auto chunk = vfs.read(h.value(), std::span<u8>(buf.data(), buf.size()));
        if (chunk.is_err()) {
            (void)vfs.close(h.value());
            return Result<std::vector<u8>, capsule::VfsError>::err(chunk.error());
        }
        if (chunk.value() == 0) {
            break;
        }
        data.insert(data.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(chunk.value()));
    }

    (void)vfs.close(h.value());
    return Result<std::vector<u8>, capsule::VfsError>::ok(std::move(data));
}

std::optional<ResourceDirInfo> try_get_resource_dir_from_module(
    const GuestMemory& memory,
    GuestAddr module_base) {

    if (module_base == 0) {
        return std::nullopt;
    }

    vitreo::pe::DosHeader dos{};
    if (!memory.read_bytes(module_base, reinterpret_cast<Byte*>(&dos), sizeof(dos)).is_ok()) {
        return std::nullopt;
    }
    if (dos.e_magic != vitreo::pe::DOS_MAGIC) {
        return std::nullopt;
    }

    const GuestAddr nt_base = module_base + static_cast<GuestAddr>(dos.e_lfanew);
    auto sig = memory.read_u32(nt_base);
    if (!sig.is_ok() || sig.value() != vitreo::pe::PE_SIGNATURE) {
        return std::nullopt;
    }

    vitreo::pe::CoffHeader coff{};
    const GuestAddr coff_addr = nt_base + 4;
    if (!memory.read_bytes(coff_addr, reinterpret_cast<Byte*>(&coff), sizeof(coff)).is_ok()) {
        return std::nullopt;
    }

    const GuestAddr opt_addr = coff_addr + sizeof(vitreo::pe::CoffHeader);
    auto magic_rd = memory.read_u16(opt_addr);
    if (!magic_rd.is_ok()) {
        return std::nullopt;
    }
    const u16 magic = magic_rd.value();

    vitreo::pe::DataDirectory rsrc{};

    if (magic == vitreo::pe::PE32_MAGIC) {
        vitreo::pe::OptionalHeader32 opt{};
        if (!memory.read_bytes(opt_addr, reinterpret_cast<Byte*>(&opt), sizeof(opt)).is_ok()) {
            return std::nullopt;
        }
        if (opt.NumberOfRvaAndSizes <= vitreo::pe::DIR_RESOURCE) {
            return std::nullopt;
        }
        rsrc = opt.DataDirectory[vitreo::pe::DIR_RESOURCE];
    } else if (magic == vitreo::pe::PE32PLUS_MAGIC) {
        vitreo::pe::OptionalHeader64 opt{};
        if (!memory.read_bytes(opt_addr, reinterpret_cast<Byte*>(&opt), sizeof(opt)).is_ok()) {
            return std::nullopt;
        }
        if (opt.NumberOfRvaAndSizes <= vitreo::pe::DIR_RESOURCE) {
            return std::nullopt;
        }
        rsrc = opt.DataDirectory[vitreo::pe::DIR_RESOURCE];
    } else {
        return std::nullopt;
    }

    if (rsrc.VirtualAddress == 0 || rsrc.Size == 0) {
        return std::nullopt;
    }

    return ResourceDirInfo{module_base, rsrc.VirtualAddress, rsrc.Size};
}

std::vector<u8> dib_to_bmp_file(const u8* dib, u32 dib_size) {
    // RT_BITMAP resources store a DIB: header + palette + pixels.
    // NSImage expects a complete BMP file, so synthesize a BITMAPFILEHEADER.
    // Supports both BITMAPCOREHEADER (12 bytes, OS/2) and
    // BITMAPINFOHEADER (40+ bytes, Win3.x).
    if (!dib || dib_size < 12) {
        return {};
    }

    u32 header_size = read_u32_le(dib + 0);
    if (header_size < 12 || header_size > dib_size) {
        return {};
    }

    u16 bit_count = 0;
    u32 palette_size = 0;

    if (header_size == 12) {
        // BITMAPCOREHEADER: bcSize(4) + bcWidth(2) + bcHeight(2) + bcPlanes(2) + bcBitCount(2) = 12
        bit_count = read_u16_le(dib + 10);
        u32 colors = 0;
        if (bit_count > 0 && bit_count <= 8) {
            colors = 1u << bit_count;
        }
        // BITMAPCOREHEADER uses 3-byte RGBTRIPLE palette entries (not 4-byte RGBQUAD)
        palette_size = colors * 3u;
    } else {
        // BITMAPINFOHEADER (40) or larger (V4=108, V5=124, etc.)
        if (header_size < 40) {
            return {};
        }
        // Offset 14: biBitCount
        if (header_size >= 16) {
            bit_count = read_u16_le(dib + 14);
        }
        // Offset 32: biClrUsed
        u32 clr_used = 0;
        if (header_size >= 36) {
            clr_used = read_u32_le(dib + 32);
        }
        u32 colors = 0;
        if (clr_used != 0) {
            colors = clr_used;
        } else if (bit_count > 0 && bit_count <= 8) {
            colors = 1u << bit_count;
        }
        palette_size = colors * 4u;
    }

    u32 off_bits = 14u + header_size + palette_size;
    u32 file_size = 14u + dib_size;
    if (off_bits > file_size) {
        off_bits = 14u + header_size;
    }

    std::vector<u8> out;
    out.resize(file_size);

    // BITMAPFILEHEADER
    out[0] = 'B';
    out[1] = 'M';
    // bfSize
    out[2] = static_cast<u8>(file_size & 0xFF);
    out[3] = static_cast<u8>((file_size >> 8) & 0xFF);
    out[4] = static_cast<u8>((file_size >> 16) & 0xFF);
    out[5] = static_cast<u8>((file_size >> 24) & 0xFF);
    // bfReserved1/bfReserved2
    out[6] = out[7] = out[8] = out[9] = 0;
    // bfOffBits
    out[10] = static_cast<u8>(off_bits & 0xFF);
    out[11] = static_cast<u8>((off_bits >> 8) & 0xFF);
    out[12] = static_cast<u8>((off_bits >> 16) & 0xFF);
    out[13] = static_cast<u8>((off_bits >> 24) & 0xFF);

    std::memcpy(out.data() + 14, dib, dib_size);
    return out;
}

/// Screen position of the client-area top-left (ClientToScreen / MapWindowPoints).
/// Matches compute_nc_insets / GetSystemMetrics frame metrics.
windowing::Point client_origin_to_desktop(windowing::HwndManager& mgr,
                                                 windowing::HWND hwnd) {
    windowing::Point out = origin_to_desktop(mgr, hwnd);
    if (hwnd == windowing::HWND_DESKTOP || hwnd == windowing::NULL_HWND) {
        return out;
    }
    const auto* w = mgr.find(hwnd);
    if (!w) {
        return out;
    }
    out.x += w->client_offset.x;
    out.y += w->client_offset.y;
    return out;
}


User32ExtManager::~User32ExtManager() {
    m_peer_window_watch.reset();  // it calls back into this manager
    stop_low_level_input();
    // The class-atom resolver captures this manager.
    clear_window_class_atom_resolver(this);
}

void User32ExtManager::size_desktop_window() {
    // Keep GetDesktopWindow/GetWindowRect consistent with the actual primary
    // display.  The desktop HWND is a permanent HwndManager entry and is the
    // root for all top-level windows.
    if (windowing::WindowData* desktop =
            m_hwnd_mgr.find(windowing::HWND_DESKTOP)) {
        i32 screen_w = 1920;
        i32 screen_h = 1080;
        m_host.get_screen_size(screen_w, screen_h);
        desktop->rect = {0, 0, screen_w, screen_h};
        desktop->client_rect = desktop->rect;
        VITREO_TRACE("[user32_ext] desktop hwnd=0x%x size=%dx%d\n",
                     windowing::HWND_DESKTOP, screen_w, screen_h);
    }
}

User32ExtManager::User32ExtManager(GuestMemory& memory,
                                   capsule::Vfs& vfs,
                                   windowing::HwndManager& hwnd_mgr,
                                   WindowClassManager& class_mgr,
                                   windowing::User32Host& host,
                                   windowing::MessageQueue& queue,
                                   std::function<std::string()>
                                       display_adapter_name_provider,
                                   windowing::CursorHost* cursor_host,
                                   bool size_desktop)
    : m_memory(memory)
    , m_vfs(vfs)
    , m_hwnd_mgr(hwnd_mgr)
    , m_class_mgr(class_mgr)
    , m_host(host)
    , m_cursor_host(cursor_host ? *cursor_host : host)
    , m_queue(queue)
    , m_display_adapter_name_provider(
          display_adapter_name_provider
              ? std::move(display_adapter_name_provider)
              : std::function<std::string()>{[] {
                    const auto* backend = ::vitreo::graphics::active_backend_device();
                    return (backend != nullptr && backend->available())
                        ? backend->backend_device_name()
                        : std::string{};
                }})
{
    set_window_class_atom_resolver(this, [this](const windowing::WindowData& win) -> u32 {
        const WindowClassData* cls = window_class(win);
        return cls != nullptr ? cls->atom : win.class_atom;
    });

    // CreateProcess(AsUser) STARTUPINFO.lpDesktop is forwarded as this env var
    // (see kernel32 CreateProcessCommon). Attach before any USER calls.
    if (const char* startup_desktop = std::getenv("VITREO_STARTUP_DESKTOP");
        startup_desktop != nullptr && startup_desktop[0] != '\0') {
        apply_startup_desktop(startup_desktop);
    }

    if (size_desktop) size_desktop_window();

    // Register native resize callback so that when the user drags the window
    // border, the HwndManager's WindowData stays in sync with the actual size.
    m_host.set_native_resize_callback(
        [this](windowing::HWND hwnd, i32 client_w, i32 client_h) {
            windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
            if (!win) return false;
            if (hwnd == m_virtual_fullscreen_hwnd &&
                m_virtual_display_width > 0 &&
                m_virtual_display_height > 0) {
                // Cocoa's physical fullscreen geometry does not change the
                // guest HWND or its display mode. The guest may deliberately
                // resize its HWND before changing the exclusive target mode.
                return true;
            }
            if (m_msgsend_mgr && win->wndproc != 0 && m_windowpos_scratch.address() != 0) {
                queue_native_action(hwnd, win->owner_thread_id,
                                    NativeActionKind::Resize, client_w, client_h);
                return true;
            }
            // Update stored client rect
            win->client_rect = {0, 0, client_w, client_h};
            // Update outer rect: keep origin, compute new size from client + non-client area.
            // Must match compute_nc_insets / AdjustWindowRect (full WS_CAPTION bits;
            // WS_EX_TOOLWINDOW → SM_CYSMCAPTION).
            i32 border_w = 0, border_h = 0;
            if (win->client_drawn_frame) {
                // The guest consumed all non-client insets.
            } else if (win->style & windowing::WS::THICKFRAME) {
                border_w = 8; border_h = 8;
            } else if (win->style & windowing::WS::DLGFRAME) {
                border_w = 4; border_h = 4;
            } else if (win->style & windowing::WS::BORDER) {
                border_w = 1; border_h = 1;
            }
            constexpr u32 WS_CAPTION_MASK = windowing::WS::CAPTION;
            constexpr u32 WS_EX_TOOLWINDOW = 0x00000080u;
            i32 caption_h = 0;
            if (!win->client_drawn_frame && (win->style & WS_CAPTION_MASK) == WS_CAPTION_MASK) {
                caption_h = (win->ex_style & WS_EX_TOOLWINDOW) ? 22 : 30;
            }
            i32 menu_h = !win->client_drawn_frame && win->has_menu ? 20 : 0;
            win->rect.right  = win->rect.left + client_w + 2 * border_w;
            win->rect.bottom = win->rect.top  + client_h + 2 * border_h + caption_h + menu_h;
            if (!win->minimized && !win->maximized) {
                win->normal_rect = win->rect;
                win->normal_client_rect = win->client_rect;
            }
            // A native resize changes the Windows client area. Record that
            // damage as an update region; do not queue WM_PAINT directly.
            // GetMessage/PeekMessage generate WM_PAINT only after higher-
            // priority posted messages (notably WM_SIZE) have drained.
            if (m_paint_mgr) {
                m_paint_mgr->invalidate_rect(
                    static_cast<u64>(hwnd), nullptr, false);
            }

            // Republish the new client size to the cross-process HWND
            // registry. A guest-driven resize reaches the registry through
            // apply_set_window_pos (geometry.cpp); a NATIVE resize -- the
            // user dragging the macOS window border -- never called
            // SetWindowPos, so without this the registry keeps the size the
            // window had when it was created.
            //
            // That stale entry is what peer processes size their presentation
            // view from: run.cpp passes the REGISTERED client size (never the
            // DXGI surface size, deliberately, so a 1x1 popup cannot expand to
            // cover siblings) to grow_hosted_peer_child_to_present_size.
            //
            // Measured on Cerious AASM: dragging the corner grew the NSWindow
            // and the guest correctly built new swapchains at the new size,
            // but 887 consecutive presents all reported view_bounds=1008x722
            // and the grow path logged zero times, because it compared against
            // a registry frozen at the creation size. The window grew and the
            // content stayed painted in the top-left at its original size.
            // Identity travels with the geometry; see the note in
            // geometry.cpp. A record first published from a resize would
            // otherwise never carry a class name for FindWindow to match.
            ipc::hwnd_registry_publish(
                static_cast<u32>(hwnd),
                win->client_rect.right - win->client_rect.left,
                win->client_rect.bottom - win->client_rect.top,
                win->owner_thread_id,
                wstring_to_utf8(win->class_name),
                wstring_to_utf8(win->title));
            publish_window_attributes(m_hwnd_mgr, hwnd);

            VITREO_TRACE( "[user32_ext] native resize callback hwnd=0x%x client=%dx%d\n",
                         hwnd, client_w, client_h);
            return false;
        });

    // Learn (Moving and Sizing Windows / WM_WINDOWPOSCHANGED): a window the
    // user moves gets WM_WINDOWPOSCHANGING / WM_WINDOWPOSCHANGED / WM_MOVE and
    // its new position from GetWindowRect, and raises LOCATIONCHANGE. AppKit
    // runs the drag itself (begin_native_window_drag), so the guest learns
    // the new origin here. Without it every screen-relative calculation the
    // guest makes (popup placement from GetWindowRect / ClientToScreen) used
    // the position the window had before the drag.
    m_host.set_native_move_callback(
        [this](windowing::HWND hwnd, i32 client_x, i32 client_y) {
            windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
            if (!win) return;
            if (hwnd == m_virtual_fullscreen_hwnd &&
                m_virtual_display_width > 0 && m_virtual_display_height > 0) return;
            const i32 x = client_x - win->client_offset.x;
            const i32 y = client_y - win->client_offset.y;
            queue_native_action(hwnd, win->owner_thread_id,
                                NativeActionKind::Move, x, y);
        });

    m_host.set_native_move_size_callback(
        [this](windowing::HWND hwnd, bool entering) {
            const auto* win = m_hwnd_mgr.find(hwnd);
            if (!win) return;
            queue_native_action(hwnd, win->owner_thread_id,
                entering ? NativeActionKind::EnterMoveSize : NativeActionKind::ExitMoveSize);
        });

    m_host.set_native_show_state_callback(
        [this](windowing::HWND hwnd, bool minimized, bool maximized) {
            windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
            if (!win) return;

            // A Dock restore or a native minimize (the title-bar button,
            // Cmd-M) is the user acting on the window through the shell, as
            // a taskbar click is on Windows: the window gets WM_SYSCOMMAND
            // SC_RESTORE / SC_MINIMIZE and DefWindowProc carries it out
            // through ShowWindow, which restores the parked rectangle and
            // sends the WM_WINDOWPOSCHANGED / WM_SIZE a restore produces.
            // The guest's own ShowWindow updates its state before asking
            // the host, so only a shell action arrives with the states apart.
            constexpr i32 SC_MINIMIZE = 0xF020;
            constexpr i32 SC_RESTORE = 0xF120;
            if (!minimized && win->minimized) {
                queue_native_action(hwnd, win->owner_thread_id,
                                    NativeActionKind::SysCommand, SC_RESTORE);
                return;
            }
            if (minimized && !win->minimized) {
                queue_native_action(hwnd, win->owner_thread_id,
                                    NativeActionKind::SysCommand, SC_MINIMIZE);
                return;
            }

            if ((minimized || maximized) &&
                !win->minimized && !win->maximized) {
                win->normal_rect = win->rect;
                win->normal_client_rect = win->client_rect;
            }
            if (minimized && win->maximized) {
                win->restore_to_maximized = true;
            }

            win->minimized = minimized;
            win->maximized = !minimized && maximized;
            win->style &= ~(windowing::WS::MINIMIZE |
                            windowing::WS::MAXIMIZE);
            if (win->minimized) {
                win->style |= windowing::WS::MINIMIZE;
            } else if (win->maximized) {
                win->style |= windowing::WS::MAXIMIZE;
            } else {
                win->restore_to_maximized = false;
            }

            VITREO_TRACE(
                "[user32_ext] native show-state callback hwnd=0x%x "
                "minimized=%u maximized=%u\n",
                hwnd, win->minimized ? 1u : 0u,
                win->maximized ? 1u : 0u);
        });

    m_host.set_native_hit_test_callback(
        [this](windowing::HWND hwnd, i32 screen_x, i32 screen_y) -> i32 {
            const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
            if (win == nullptr || win->wndproc == 0) {
                return 1; // HTCLIENT
            }
            return local_hit_test(hwnd, screen_x, screen_y);
        });
}


void User32ExtManager::queue_native_action(windowing::HWND hwnd, u32 thread_id,
    NativeActionKind kind, i32 first, i32 second) {
    bool wake = false;
    {
        std::lock_guard lock(m_native_resize_mutex);
        wake = std::none_of(m_pending_native_actions.begin(), m_pending_native_actions.end(),
            [hwnd](const auto& action) { return action.hwnd == hwnd; });
        // These SysCommands are native show-state observations (minimize /
        // restore), not independent guest messages. Coalesce only matching
        // pending state observations; an intervening opposite state and any
        // retry after draining remain distinct.
        if (kind == NativeActionKind::SysCommand) {
            const auto previous = std::find_if(m_pending_native_actions.rbegin(),
                m_pending_native_actions.rend(), [&](const auto& action) {
                    return action.hwnd == hwnd && action.thread_id == thread_id &&
                           action.kind == NativeActionKind::SysCommand;
                });
            if (previous != m_pending_native_actions.rend() &&
                previous->first == first && previous->second == second) return;
        }
        const bool geometry = kind == NativeActionKind::Resize || kind == NativeActionKind::Move;
        if (geometry && !m_pending_native_actions.empty()) {
            auto& last = m_pending_native_actions.back();
            if (last.hwnd == hwnd && last.thread_id == thread_id && last.kind == kind) {
                last.first = first;
                last.second = second;
                return;
            }
        }
        m_pending_native_actions.push_back({hwnd, thread_id, kind, first, second});
    }
    if (wake) {
        windowing::MSG message{};
        message.hwnd = hwnd; // WM_NULL wakes the owner without guest side effects.
        m_queue.post(message);
    }
}

void User32ExtManager::drain_pending_native_resizes(u32 thread_id) {
    static thread_local bool draining = false;
    if (draining) return;
    std::vector<PendingNativeAction> pending;
    {
        std::lock_guard lock(m_native_resize_mutex);
        for (auto it = m_pending_native_actions.begin(); it != m_pending_native_actions.end();) {
            if (it->thread_id == thread_id) {
                pending.push_back(*it);
                it = m_pending_native_actions.erase(it);
            } else ++it;
        }
    }
    struct Guard { bool& value; ~Guard() { value = false; } } guard{draining};
    draining = true;
    // Generated from the SDK winuser.h. Learn defines once-per-gesture
    // messages with unused parameters and OBJID_WINDOW / CHILDID_SELF events.
    constexpr u32 enter_message = 0x0231;
    constexpr u32 exit_message = 0x0232;
    constexpr u32 start_event = 0x000A;
    constexpr u32 end_event = 0x000B;
    for (const auto& action : pending) {
        const auto hwnd = action.hwnd;
        const auto* win = m_hwnd_mgr.find(hwnd);
        if (!win || win->owner_thread_id != thread_id) continue;
        // A host event may have been queued before exclusive-mode entry.
        // Recheck when consuming it so an old physical size/origin cannot
        // undo the guest's newly published display/window geometry.
        if ((action.kind == NativeActionKind::Resize ||
             action.kind == NativeActionKind::Move) &&
            hwnd == m_virtual_fullscreen_hwnd &&
            m_virtual_display_width > 0 && m_virtual_display_height > 0) continue;
        if (action.kind == NativeActionKind::EnterMoveSize ||
            action.kind == NativeActionKind::ExitMoveSize) {
            const bool entering = action.kind == NativeActionKind::EnterMoveSize;
            if (m_msgsend_mgr)
                (void)m_msgsend_mgr->send_message(hwnd, entering ? enter_message : exit_message, 0, 0);
            notify_win_event(entering ? start_event : end_event, hwnd);
        } else if (action.kind == NativeActionKind::SysCommand) {
            constexpr u32 syscommand_message = 0x0112;  // WM_SYSCOMMAND
            if (m_msgsend_mgr) {
                (void)m_msgsend_mgr->send_message(hwnd, syscommand_message,
                                                  static_cast<u64>(static_cast<u32>(action.first)), 0);
            }
        } else if (action.kind == NativeActionKind::Resize) {
            if (win->client_rect.width() == action.first && win->client_rect.height() == action.second) continue;
            const i32 nonclient_w = win->rect.width() - win->client_rect.width();
            const i32 nonclient_h = win->rect.height() - win->client_rect.height();
            (void)apply_set_window_pos(hwnd, windowing::HWND_TOP, 0, 0,
                action.first + nonclient_w, action.second + nonclient_h,
                0x0002u | 0x0004u | 0x0010u, true, true);
        } else {
            if (win->rect.left == action.first && win->rect.top == action.second) continue;
            m_applying_native_move = hwnd;
            (void)apply_set_window_pos(hwnd, windowing::HWND_TOP,
                action.first, action.second, 0, 0, 0x0001u | 0x0004u | 0x0010u);
            m_applying_native_move = windowing::NULL_HWND;
        }
    }
}

i32 User32ExtManager::local_hit_test(windowing::HWND hwnd, i32 screen_x,
                                     i32 screen_y) {
    if (m_msgsend_mgr == nullptr) return 1; // HTCLIENT
    const windowing::WindowData* win = m_hwnd_mgr.find(hwnd);
    if (win == nullptr || win->wndproc == 0) return 1; // HTCLIENT
    const u64 lparam = (static_cast<u64>(static_cast<u16>(screen_y)) << 16) |
                       static_cast<u16>(screen_x);
    return static_cast<i32>(
        m_msgsend_mgr->send_message(hwnd, windowing::WM::NCHITTEST, 0, lparam));
}

bool User32ExtManager::route_cursor_input(windowing::MSG& msg, bool removed,
                                           windowing::MSG* deferred_cursor) {
    const windowing::WindowData* win = m_hwnd_mgr.find(msg.hwnd);
    if (m_msgsend_mgr == nullptr || win == nullptr || win->wndproc == 0) {
        msg.cursor_hwnd = windowing::NULL_HWND;
        return true;
    }
    const u32 thread_id = win->owner_thread_id;
    // The window under the cursor hot spot gets the message (Learn "About
    // Mouse Input"; WindowFromPoint: hidden and disabled windows are not
    // hit): the host names the top-level window (or the child whose own view
    // it hit), and the HWND tree decides which descendant contains the
    // point. A child the host draws natively (a list view on an
    // NSTableView) has no view the host hit-tests as that HWND, which sent
    // a right click on a list row to the frame window instead of the list.
    // Captured input (cursor_hwnd unset) keeps the capture window.
    if (msg.cursor_hwnd != windowing::NULL_HWND) {
        constexpr u32 kCwpSkipInvisible = 0x0001u, kCwpSkipDisabled = 0x0002u;
        windowing::HWND hit = msg.hwnd;
        for (;;) {
            const windowing::Point origin = client_origin_to_desktop(m_hwnd_mgr, hit);
            const windowing::HWND child = m_hwnd_mgr.child_window_from_point(
                hit, windowing::Point{msg.pt.x - origin.x, msg.pt.y - origin.y},
                kCwpSkipInvisible | kCwpSkipDisabled);
            if (child == windowing::NULL_HWND || child == hit) break;
            const windowing::WindowData* cw = m_hwnd_mgr.find(child);
            // A child of another thread, or one with no procedure in this
            // process (a hosted peer), is left to the host's routing.
            if (cw == nullptr || cw->wndproc == 0 || cw->owner_thread_id != thread_id) break;
            hit = child;
        }
        if (hit != msg.hwnd && !is_virtual_fullscreen_window(msg.hwnd)) {
            const windowing::Point origin = client_origin_to_desktop(m_hwnd_mgr, hit);
            if (msg.cursor_hwnd == msg.hwnd) msg.cursor_hwnd = hit;
            msg.hwnd = hit;
            msg.lParam = (static_cast<u64>(static_cast<u16>(msg.pt.y - origin.y)) << 16) |
                         static_cast<u16>(msg.pt.x - origin.x);
        }
    }
    std::vector<windowing::HWND> passed;
    for (;;) {
        // WM_NCHITTEST's point is the client message's point in the screen
        // space GetWindowRect / ClientToScreen use (Learn WM_NCHITTEST: "screen
        // coordinates"), so DefWindowProc's hit test and the window's own
        // rectangle agree: ClientToScreen(lParam) of the client message. The
        // host pointer origin can differ from the window model's by the
        // native chrome's non-client offset.
        const windowing::Point hit_origin = is_virtual_fullscreen_window(msg.hwnd)
            ? windowing::Point{0, 0}
            : client_origin_to_desktop(m_hwnd_mgr, msg.hwnd);
        const windowing::Point hit_point{
            hit_origin.x + static_cast<i16>(msg.lParam & 0xFFFFu),
            hit_origin.y + static_cast<i16>((msg.lParam >> 16) & 0xFFFFu)};
        if (windowing::diag::input_diag() && msg.message != windowing::WM::MOUSEMOVE) {
            const windowing::WindowData* w = m_hwnd_mgr.find(msg.hwnd);
            std::fprintf(stderr,
                "[input] route msg=0x%x hwnd=0x%x wp=0x%llx lp=(%d,%d) pt=(%d,%d) origin=(%d,%d) "
                "rect=(%d,%d,%d,%d) client=(%d,%d,%d,%d) off=(%d,%d)\n",
                msg.message, msg.hwnd, static_cast<unsigned long long>(msg.wParam),
                static_cast<i16>(msg.lParam & 0xFFFFu), static_cast<i16>((msg.lParam >> 16) & 0xFFFFu),
                msg.pt.x, msg.pt.y, hit_origin.x, hit_origin.y,
                w ? w->rect.left : 0, w ? w->rect.top : 0, w ? w->rect.right : 0, w ? w->rect.bottom : 0,
                w ? w->client_rect.left : 0, w ? w->client_rect.top : 0, w ? w->client_rect.right : 0,
                w ? w->client_rect.bottom : 0, w ? w->client_offset.x : 0, w ? w->client_offset.y : 0);
        }
        const auto routed = mouse_hit_routing::route(
            msg, hit_point, removed,
            [this, deferred_cursor](windowing::HWND hwnd, u32 message,
                                    u64 wparam, u64 lparam) {
                if (deferred_cursor != nullptr && message == windowing::WM::SETCURSOR) {
                    *deferred_cursor = windowing::MSG{hwnd, message, wparam, lparam};
                    return u64{0};
                }
                return m_msgsend_mgr->send_message(hwnd, message, wparam, lparam);
            });
        if (routed != mouse_hit_routing::Routed::Transparent) {
            return routed != mouse_hit_routing::Routed::Dropped;
        }
        passed.push_back(msg.hwnd);
        const windowing::HWND beneath =
            m_hwnd_mgr.window_from_point_beneath(msg.pt, passed, thread_id);
        const windowing::WindowData* next = m_hwnd_mgr.find(beneath);
        if (beneath == windowing::HWND_DESKTOP || next == nullptr || next->wndproc == 0) {
            return false;
        }
        const windowing::Point origin = is_virtual_fullscreen_window(beneath)
            ? windowing::Point{0, 0}
            : client_origin_to_desktop(m_hwnd_mgr, beneath);
        msg.hwnd = beneath;
        msg.cursor_hwnd = beneath;
        msg.lParam = (static_cast<u64>(static_cast<u16>(msg.pt.y - origin.y)) << 16) |
                     static_cast<u16>(msg.pt.x - origin.x);
    }
}

void User32ExtManager::send_routed_cursor(const windowing::MSG& cursor) {
    if (cursor.message != 0 && m_msgsend_mgr != nullptr) {
        (void)m_msgsend_mgr->send_message(cursor.hwnd, cursor.message,
                                          cursor.wParam, cursor.lParam);
    }
}

} // namespace vitreo::winapi::user32

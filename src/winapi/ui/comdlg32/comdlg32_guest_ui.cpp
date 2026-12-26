// SPDX-License-Identifier: LGPL-2.1-only

/// @file comdlg32_guest_ui.cpp
/// @brief Guest calls, guest temporary memory and DLGTEMPLATE building for
///        comdlg32's guest-HWND dialogs (see comdlg32_guest_ui.hpp).

#include "winapi/ui/comdlg32/comdlg32_guest_ui.hpp"

#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"

#include <cstdio>
#include <mutex>
#include <set>
#include <vector>

namespace vitreo::winapi::inline comdlg32 {

namespace {

struct Runtime {
    std::mutex mutex;
    ComdlgGuestCall call;
    ThunkRegistry* thunks{nullptr};
};

Runtime& runtime() {
    static Runtime r;
    return r;
}

}  // namespace

void set_comdlg32_guest_call(ComdlgGuestCall call) {
    std::lock_guard lock(runtime().mutex);
    runtime().call = std::move(call);
}

void set_comdlg32_thunk_registry(ThunkRegistry* thunks) {
    std::lock_guard lock(runtime().mutex);
    runtime().thunks = thunks;
}

namespace guest_ui {

namespace {

std::pair<ComdlgGuestCall, ThunkRegistry*> snapshot() {
    std::lock_guard lock(runtime().mutex);
    return {runtime().call, runtime().thunks};
}

}  // namespace

bool available() {
    auto [call, thunks] = snapshot();
    return call && thunks != nullptr;
}

u64 call(Marshaler& m, const char* dll, const char* name, std::initializer_list<u64> args, bool* missing) {
    if (missing) *missing = false;
    auto [guest, thunks] = snapshot();
    if (!guest || thunks == nullptr) {
        if (missing) *missing = true;
        return 0;
    }
    auto fn = thunks->get_thunk_address(dll, name);
    if (fn.is_err()) {
        if (missing) *missing = true;
        return 0;
    }
    std::vector<u64> values(args);
    return guest(fn.value(), values.data(), values.size(), m.cpu_is_64bit());
}

u64 call_ptr(Marshaler& m, GuestAddr fn, std::initializer_list<u64> args) {
    auto [guest, thunks] = snapshot();
    (void)thunks;
    if (!guest || fn == 0) return 0;
    std::vector<u64> values(args);
    return guest(fn, values.data(), values.size(), m.cpu_is_64bit());
}

GuestAddr internal_proc(const char* name) {
    auto [guest, thunks] = snapshot();
    (void)guest;
    if (thunks == nullptr) return 0;
    auto fn = thunks->get_thunk_address("comdlg32.dll", name, true);
    return fn.is_ok() ? fn.value() : 0;
}

Temp::Temp(Marshaler& m, u32 bytes) : m_(m) {
    constexpr u32 LMEM_ZEROINIT = 0x40;
    at_ = static_cast<GuestAddr>(call(m, "kernel32.dll", "LocalAlloc", {LMEM_ZEROINIT, bytes}));
}

Temp::~Temp() {
    if (at_ != 0) (void)call(m_, "kernel32.dll", "LocalFree", {at_});
}

void write_wide(Marshaler& m, GuestAddr at, std::u16string_view s) {
    for (usize i = 0; i < s.size(); ++i) (void)m.write_u16(at + i * 2, s[i]);
    (void)m.write_u16(at + s.size() * 2, 0);
}

std::u16string read_wide(Marshaler& m, GuestAddr at, usize max_units) {
    std::u16string s;
    if (at == 0) return s;
    for (usize i = 0; i < max_units; ++i) {
        const u16 c = m.read_u16(at + i * 2).value_or(0);
        if (c == 0) break;
        s.push_back(static_cast<char16_t>(c));
    }
    return s;
}

std::u16string window_text(Marshaler& m, u64 hwnd) {
    if (hwnd == 0) return {};
    const u64 len = call(m, "user32.dll", "GetWindowTextLengthW", {hwnd}) & 0xFFFFFFFFu;
    const u32 cch = static_cast<u32>(len) + 1;
    Temp buf(m, cch * 2 + 2);
    if (!buf) return {};
    (void)call(m, "user32.dll", "GetWindowTextW", {hwnd, buf.at(), cch});
    return read_wide(m, buf.at(), cch);
}

void set_window_text(Marshaler& m, u64 hwnd, std::u16string_view s) {
    Temp buf(m, static_cast<u32>(s.size() * 2 + 2));
    if (!buf) return;
    write_wide(m, buf.at(), s);
    (void)call(m, "user32.dll", "SetWindowTextW", {hwnd, buf.at()});
}

u64 item(Marshaler& m, u64 dlg, u32 id) {
    return call(m, "user32.dll", "GetDlgItem", {dlg, id}) & (m.cpu_is_64bit() ? ~u64{0} : 0xFFFFFFFFu);
}

u64 send(Marshaler& m, u64 hwnd, u32 msg, u64 wp, u64 lp) {
    return call(m, "user32.dll", "SendMessageW", {hwnd, msg, wp, lp});
}

u64 send_item(Marshaler& m, u64 dlg, u32 id, u32 msg, u64 wp, u64 lp) {
    const u64 h = item(m, dlg, id);
    return h == 0 ? 0 : send(m, h, msg, wp, lp);
}

void show(Marshaler& m, u64 dlg, u32 id, bool visible) {
    if (const u64 h = item(m, dlg, id)) (void)call(m, "user32.dll", "ShowWindow", {h, visible ? SW_SHOW : SW_HIDE});
}

void enable(Marshaler& m, u64 dlg, u32 id, bool enabled) {
    if (const u64 h = item(m, dlg, id)) (void)call(m, "user32.dll", "EnableWindow", {h, enabled ? 1u : 0u});
}

bool checked(Marshaler& m, u64 dlg, u32 id) {
    const u64 h = item(m, dlg, id);
    return h != 0 && (send(m, h, BM_GETCHECK, 0, 0) & 0xFFFFFFFFu) == 1;
}

void set_check(Marshaler& m, u64 dlg, u32 id, bool on) {
    if (const u64 h = item(m, dlg, id)) (void)send(m, h, BM_SETCHECK, on ? 1u : 0u, 0);
}

u32 register_message(Marshaler& m, std::u16string_view name) {
    Temp buf(m, static_cast<u32>(name.size() * 2 + 2));
    if (!buf) return 0;
    write_wide(m, buf.at(), name);
    return static_cast<u32>(call(m, "user32.dll", "RegisterWindowMessageW", {buf.at()}));
}

std::u16string from_ansi(std::string_view bytes) {
    if (bytes.empty()) return {};
    std::vector<u16> out(bytes.size() + 1);
    const auto r = codepage::multi_byte_to_wide(codepage::ansi_code_page(), 0,
                                                reinterpret_cast<const u8*>(bytes.data()), bytes.size(),
                                                out.data(), out.size());
    return std::u16string(reinterpret_cast<const char16_t*>(out.data()), r.count);
}

std::string to_ansi(std::u16string_view s) {
    if (s.empty()) return {};
    std::vector<u8> out(s.size() * 4 + 1);
    const auto r = codepage::wide_to_multi_byte(codepage::ansi_code_page(), 0,
                                                reinterpret_cast<const u16*>(s.data()), s.size(), out.data(),
                                                out.size(), nullptr, false);
    return std::string(reinterpret_cast<const char*>(out.data()), r.count);
}

std::vector<u8> build_template(u32 style, u32 ex_style, i16 x, i16 y, i16 cx, i16 cy,
                               std::u16string_view caption, const std::vector<TemplateItem>& items,
                               u16 font_points, std::u16string_view font) {
    constexpr u32 DS_SETFONT = 0x40;
    std::vector<u8> b;
    auto u16v = [&](u16 v) {
        b.push_back(static_cast<u8>(v));
        b.push_back(static_cast<u8>(v >> 8));
    };
    auto u32v = [&](u32 v) {
        u16v(static_cast<u16>(v));
        u16v(static_cast<u16>(v >> 16));
    };
    auto str = [&](std::u16string_view s) {
        for (char16_t c : s) u16v(c);
        u16v(0);
    };
    auto align4 = [&] {
        while (b.size() % 4) b.push_back(0);
    };
    u32v(style | DS_SETFONT);
    u32v(ex_style);
    u16v(static_cast<u16>(items.size()));
    u16v(static_cast<u16>(x));
    u16v(static_cast<u16>(y));
    u16v(static_cast<u16>(cx));
    u16v(static_cast<u16>(cy));
    u16v(0);  // no menu
    u16v(0);  // default class
    str(caption);
    u16v(font_points);
    str(font);
    for (const TemplateItem& it : items) {
        align4();
        u32v(it.style);
        u32v(it.ex_style);
        u16v(static_cast<u16>(it.x));
        u16v(static_cast<u16>(it.y));
        u16v(static_cast<u16>(it.cx));
        u16v(static_cast<u16>(it.cy));
        u16v(it.id);
        u16v(0xFFFF);
        u16v(it.cls);
        str(it.text != nullptr ? std::u16string_view(it.text) : std::u16string_view());
        u16v(0);  // no creation data
    }
    return b;
}

void unimplemented_once(const std::string& what) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(what).second) std::fprintf(stderr, "[vitreo] UNIMPLEMENTED comdlg32!%s\n", what.c_str());
}

}  // namespace guest_ui

}  // namespace vitreo::winapi::comdlg32

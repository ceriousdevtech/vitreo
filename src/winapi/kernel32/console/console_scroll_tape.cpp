// SPDX-License-Identifier: LGPL-2.1-only

/// @file console_scroll_tape.cpp
/// @brief ScrollConsoleScreenBufferA/W, SetConsoleCP, GetConsoleProcessList,
///        SetComputerNameExW and the tape APIs.
///
/// Contract: Learn (ScrollConsoleScreenBuffer, SetConsoleCP,
/// GetConsoleProcessList, SetComputerNameEx, GetTapeStatus, GetTapePosition,
/// GetTapeParameters, SetTapeParameters, SetTapePosition, PrepareTape,
/// EraseTape, CreateTapePartition, WriteTapemark) and
/// tools/oracle_probe/k32_misc_console_tape_probe.c (x64 = x86):
///  - every tape API returns its error code and sets it as the last error:
///    ERROR_INVALID_HANDLE for no object, ERROR_INVALID_PARAMETER for a
///    handle that is not a tape device (the capsule has no tape drive);
///    GetTapeParameters with an operation other than GET_TAPE_MEDIA /
///    GET_TAPE_DRIVE_INFORMATION returns ERROR_INVALID_FUNCTION without
///    touching the last error; GetTapePosition zeroes its outputs first.
///  - SetConsoleCP takes an installed code page (0 and unknown ones are
///    ERROR_INVALID_PARAMETER); GetConsoleProcessList with no room or no
///    array is ERROR_INVALID_PARAMETER and returns 0.
///  - ScrollConsoleScreenBuffer on a handle that is not a console screen
///    buffer is ERROR_INVALID_HANDLE.
///  - SetComputerNameExW: a type that cannot be set or an invalid name is
///    ERROR_INVALID_PARAMETER; the physical forms check the caller's right
///    first (ERROR_ACCESS_DENIED for a limited token).

#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {

// ---------------------------------------------------------------------------
// ScrollConsoleScreenBuffer
// ---------------------------------------------------------------------------

using Region = ConsoleManager::Region;

bool read_rect(Marshaler& m, GuestAddr p, Region& r) {
    const auto l = m.read_u16(p), t = m.read_u16(p + 2), rr = m.read_u16(p + 4), b = m.read_u16(p + 6);
    if (l.is_err() || t.is_err() || rr.is_err() || b.is_err()) return false;
    r = {static_cast<i16>(l.value()), static_cast<i16>(t.value()), static_cast<i16>(rr.value()),
         static_cast<i16>(b.value())};
    return true;
}

Region intersect(const Region& a, const Region& b) {
    return {std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right),
            std::min(a.bottom, b.bottom)};
}

bool empty(const Region& r) { return r.left > r.right || r.top > r.bottom; }

// BOOL ScrollConsoleScreenBuffer(HANDLE, const SMALL_RECT* lpScrollRectangle,
//     const SMALL_RECT* lpClipRectangle, COORD dwDestinationOrigin,
//     const CHAR_INFO* lpFill)
void scroll(Marshaler& m, ConsoleManager& cm, bool wide) {
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr scroll_ptr = m.arg_ptr(1);
    const GuestAddr clip_ptr = m.arg_ptr(2);
    const u32 origin = static_cast<u32>(m.arg(3));
    const GuestAddr fill_ptr = m.arg_ptr(4);
    const ConsoleManager::BufferInfo info = cm.screen_buffer_info(h);
    // The whole buffer, read through the same path ReadConsoleOutput uses
    // (it validates the handle and sets the error).
    const i16 cols = info.cols, rows = info.rows;
    std::vector<ConsoleManager::Cell> cells(static_cast<usize>(std::max<i16>(cols, 0)) *
                                            static_cast<usize>(std::max<i16>(rows, 0)));
    Region whole{0, 0, static_cast<i16>(cols - 1), static_cast<i16>(rows - 1)};
    Region all = whole;
    std::vector<u8> copied;
    if (!cm.read_output_cells(h, cells, cols, rows, 0, 0, all, copied)) {
        m.set_return(0);
        return;
    }
    Region source;
    if (scroll_ptr == 0 || !read_rect(m, scroll_ptr, source) || fill_ptr == 0) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    Region clip = whole;
    if (clip_ptr != 0) {
        if (!read_rect(m, clip_ptr, clip)) {
            set_last_error(error_codes::ERROR_NOACCESS);
            m.set_return(0);
            return;
        }
        clip = intersect(clip, whole);
    }
    const Region src = intersect(source, whole);
    ConsoleManager::Cell fill;
    const u16 fch = m.read_u16(fill_ptr).value_or(u' ');
    fill.attr = m.read_u16(fill_ptr + 2).value_or(0x07);
    if (wide) {
        fill.ch = fch;
    } else {
        const u8 byte = static_cast<u8>(fch & 0xFF);
        u16 unit = byte;
        if (byte != 0) (void)codepage::multi_byte_to_wide(cm.output_code_page(), 0, &byte, 1, &unit, 1);
        fill.ch = unit;
    }
    if (empty(src) || empty(clip)) {
        m.set_return(1);
        return;
    }
    const i16 dx = static_cast<i16>(origin & 0xFFFF);
    const i16 dy = static_cast<i16>(origin >> 16);
    const auto at = [&](i16 x, i16 y) -> ConsoleManager::Cell& {
        return cells[static_cast<usize>(y) * static_cast<usize>(cols) + static_cast<usize>(x)];
    };
    std::vector<ConsoleManager::Cell> result = cells;
    const auto put = [&](i16 x, i16 y, const ConsoleManager::Cell& c) {
        if (x < clip.left || x > clip.right || y < clip.top || y > clip.bottom) return;
        result[static_cast<usize>(y) * static_cast<usize>(cols) + static_cast<usize>(x)] = c;
    };
    // The source cells the destination does not cover take the fill.
    const Region dest{dx, dy, static_cast<i16>(dx + (src.right - src.left)),
                      static_cast<i16>(dy + (src.bottom - src.top))};
    for (i16 y = src.top; y <= src.bottom; ++y) {
        for (i16 x = src.left; x <= src.right; ++x) {
            if (x >= dest.left && x <= dest.right && y >= dest.top && y <= dest.bottom) continue;
            put(x, y, fill);
        }
    }
    for (i16 y = src.top; y <= src.bottom; ++y) {
        for (i16 x = src.left; x <= src.right; ++x) {
            const i16 tx = static_cast<i16>(dx + (x - src.left));
            const i16 ty = static_cast<i16>(dy + (y - src.top));
            if (tx < 0 || ty < 0 || tx >= cols || ty >= rows) continue;
            put(tx, ty, at(x, y));
        }
    }
    Region out = whole;
    if (!cm.write_output_cells(h, result, cols, rows, 0, 0, out)) {
        m.set_return(0);
        return;
    }
    m.set_return(1);
}

void ScrollConsoleScreenBufferW(Marshaler& m, ConsoleManager& cm) { scroll(m, cm, true); }
void ScrollConsoleScreenBufferA(Marshaler& m, ConsoleManager& cm) { scroll(m, cm, false); }

// ---------------------------------------------------------------------------
// Tape APIs: the capsule has no tape device.
// ---------------------------------------------------------------------------

struct TapeCtx {
    HandleTable& handles;
};

u32 tape_error(TapeCtx& c, Handle h) {
    const bool pseudo = h == static_cast<Handle>(-1) || h == static_cast<Handle>(-2);
    const u32 error = !pseudo && c.handles.get_type(h) == HandleType::Invalid
                          ? error_codes::ERROR_INVALID_HANDLE
                          : error_codes::ERROR_INVALID_PARAMETER;
    set_last_error(error);
    return error;
}

void GetTapeStatus(Marshaler& m, TapeCtx& c) { m.set_return(tape_error(c, static_cast<Handle>(m.arg(0)))); }

void GetTapePosition(Marshaler& m, TapeCtx& c) {
    for (usize i = 2; i <= 4; ++i) {
        if (m.arg_ptr(i) != 0) (void)m.write_u32(m.arg_ptr(i), 0);
    }
    m.set_return(tape_error(c, static_cast<Handle>(m.arg(0))));
}

void GetTapeParameters(Marshaler& m, TapeCtx& c) {
    const u32 operation = static_cast<u32>(m.arg(1));
    if (operation != 0 /*GET_TAPE_MEDIA_INFORMATION*/ && operation != 1 /*DRIVE*/) {
        m.set_return(1u);  // ERROR_INVALID_FUNCTION, last error untouched
        return;
    }
    m.set_return(tape_error(c, static_cast<Handle>(m.arg(0))));
}

void tape_generic(Marshaler& m, TapeCtx& c) { m.set_return(tape_error(c, static_cast<Handle>(m.arg(0)))); }

constexpr ExportRow<TapeCtx> kTapeExports[] = {
    row<TapeCtx, GetTapeStatus>("GetTapeStatus", 0, 4),
    row<TapeCtx, GetTapePosition>("GetTapePosition", 0, 20),
    row<TapeCtx, GetTapeParameters>("GetTapeParameters", 0, 16),
    row<TapeCtx, tape_generic>("SetTapeParameters", 0, 12),
    row<TapeCtx, tape_generic>("SetTapePosition", 0, 24),
    row<TapeCtx, tape_generic>("PrepareTape", 0, 12),
    row<TapeCtx, tape_generic>("EraseTape", 0, 12),
    row<TapeCtx, tape_generic>("CreateTapePartition", 0, 16),
    row<TapeCtx, tape_generic>("WriteTapemark", 0, 16),
};

constexpr ExportRow<ConsoleManager> kScrollExports[] = {
    row<ConsoleManager, ScrollConsoleScreenBufferW>("ScrollConsoleScreenBufferW", 0, 20),
    row<ConsoleManager, ScrollConsoleScreenBufferA>("ScrollConsoleScreenBufferA", 0, 20),
};

// ---------------------------------------------------------------------------
// GetConsoleProcessList, SetConsoleCP, SetComputerNameExW
// ---------------------------------------------------------------------------

struct MiscCtx {
    ConsoleManager& console;
    ProcessManager& processes;
    Kernel32ExtManager& k32;
};

// DWORD GetConsoleProcessList(LPDWORD lpdwProcessList, DWORD dwProcessCount)
void GetConsoleProcessList(Marshaler& m, MiscCtx& c) {
    const GuestAddr list = m.arg_ptr(0);
    const u32 count = static_cast<u32>(m.arg(1));
    if (list == 0 || count == 0) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (!c.console.is_attached()) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        m.set_return(0);
        return;
    }
    // The processes attached to this console that Vitreo can name: this
    // one (the most recently attached comes first on Windows).
    (void)m.write_u32(list, c.processes.get_current_process_id());
    m.set_return(1);
}

void SetConsoleCP(Marshaler& m, MiscCtx& c) { c.k32.impl_SetConsoleCP(m); }

bool netbios_name_ok(const std::u16string& name) {
    if (name.empty() || name.size() > 15) return false;
    static constexpr std::u16string_view kBad = u"\\/:*?\"<>|,~!@#$%^&'.(){} ";
    return std::none_of(name.begin(), name.end(),
                        [](char16_t ch) { return kBad.find(ch) != std::u16string_view::npos; });
}

bool dns_label_ok(const std::u16string& name, bool domain) {
    if (name.empty() || name.size() > (domain ? 255u : 63u)) return false;
    return std::all_of(name.begin(), name.end(), [domain](char16_t ch) {
        return (ch >= u'a' && ch <= u'z') || (ch >= u'A' && ch <= u'Z') || (ch >= u'0' && ch <= u'9') ||
               ch == u'-' || (domain && ch == u'.');
    });
}

// BOOL SetComputerNameExW(COMPUTER_NAME_FORMAT NameType, LPCWSTR lpBuffer)
void SetComputerNameExW(Marshaler& m, MiscCtx& c) {
    const u32 type = static_cast<u32>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const bool physical = type >= 5 && type <= 7;
    const bool settable = type <= 2 || physical;
    if (!settable) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (physical && !c.k32.process_is_elevated()) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0);
        return;
    }
    std::u16string name;
    for (GuestAddr p = buffer; buffer != 0 && name.size() < 300; p += 2) {
        const u16 ch = m.read_u16(p).value_or(0);
        if (ch == 0) break;
        name.push_back(static_cast<char16_t>(ch));
    }
    const u32 kind = physical ? type - 5 : type;  // 0 NetBIOS, 1 DNS host, 2 DNS domain
    const bool ok = kind == 0 ? netbios_name_ok(name) : dns_label_ok(name, kind == 2);
    if (buffer == 0 || !ok) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }
    if (!c.k32.process_is_elevated()) {
        set_last_error(error_codes::ERROR_ACCESS_DENIED);
        m.set_return(0);
        return;
    }
    // An elevated rename records the name the machine takes at the next
    // boot; the capsule has no pending-name store.
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true)) {
        std::fprintf(stderr, "[vitreo] UNIMPLEMENTED kernel32!SetComputerNameExW: elevated rename\n");
    }
    set_last_error(error_codes::ERROR_NOT_SUPPORTED);
    m.set_return(0);
}

constexpr ExportRow<MiscCtx> kMiscExports[] = {
    row<MiscCtx, GetConsoleProcessList>("GetConsoleProcessList", 0, 8),
    row<MiscCtx, SetConsoleCP>("SetConsoleCP", 0, 4),
    row<MiscCtx, SetComputerNameExW>("SetComputerNameExW", 0, 8),
};

}  // namespace

DllExports make_console_scroll_tape_exports(ConsoleManager& console, HandleTable& handles,
                                            ProcessManager& processes, Kernel32ExtManager& k32) {
    DllExports exports;
    append_rows(exports, kScrollExports, console);
    append_rows(exports, kTapeExports, std::make_shared<TapeCtx>(TapeCtx{handles}));
    append_rows(exports, kMiscExports, std::make_shared<MiscCtx>(MiscCtx{console, processes, k32}));
    return exports;
}

} // namespace vitreo::winapi::kernel32

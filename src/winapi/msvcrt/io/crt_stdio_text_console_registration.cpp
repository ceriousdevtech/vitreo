// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_text_console_registration.cpp
/// @brief Standard-stream character I/O (getchar, getwchar, _fgetwchar, putc,
///        putwchar, _fputwchar, _putws, fputws, fgetws, perror, _wperror),
///        console input (_getch, _getche, _getwch, _getwche, _kbhit, _ungetch,
///        _ungetwch, _putwch), and the descriptor/path time and size calls
///        (_chsize_s, _futime32/64, _futime, _utime32/64, _wutime32/64, _utime,
///        _wutime, utime).
///
/// Every contract here is measured on Windows 10.0.26200 msvcrt.dll and
/// ucrtbase.dll, x86 and x64 (tests/winapi/msvcrt/oracle/crt_m1c_probe.c).

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/msvcrt/runtime/crt_init.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "capsule/vfs/vfs.hpp"
#include "core/cpu/state/cpu_state.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

#include "crt_getch_table.inc"

constexpr u32 kEof = 0xFFFFFFFFu;
constexpr u32 kWeof = 0xFFFFu;
constexpr u32 kEilseq = 42;

/// Run @p body with the export's argument slots replaced by @p args, then put
/// the caller's slots back. Lets one export reuse another's handler.
template <class Body>
void with_args(Marshaler& m, std::initializer_list<u64> args, Body&& body) {
    cpu::CpuState* cpu = m.cpu();
    if (cpu == nullptr) return;
    if (m.cpu_is_64bit()) {
        const u64 saved[4] = {cpu->gpr.rcx, cpu->gpr.rdx, cpu->gpr.r8, cpu->gpr.r9};
        usize i = 0;
        for (u64 a : args) {
            if (i == 0) cpu->gpr.rcx = a;
            if (i == 1) cpu->gpr.rdx = a;
            if (i == 2) cpu->gpr.r8 = a;
            if (i == 3) cpu->gpr.r9 = a;
            ++i;
        }
        body();
        cpu->gpr.rcx = saved[0]; cpu->gpr.rdx = saved[1];
        cpu->gpr.r8 = saved[2];  cpu->gpr.r9 = saved[3];
        return;
    }
    const GuestAddr sp = static_cast<GuestAddr>(cpu->gpr.rsp & 0xFFFFFFFFu);
    std::vector<u32> saved;
    usize i = 0;
    for (u64 a : args) {
        const GuestAddr slot = sp + 4 + 4 * i;
        saved.push_back(m.memory().read_u32(slot).value_or(0));
        (void)m.memory().write_u32(slot, static_cast<u32>(a));
        ++i;
    }
    body();
    for (usize j = 0; j < saved.size(); ++j)
        (void)m.memory().write_u32(sp + 4 + 4 * j, saved[j]);
}

const ExportHandler* find_handler(const DllExports& exports, const char* name) {
    for (const auto& e : exports.entries)
        if (e.name == name) return &e.handler;
    return nullptr;
}

/// One wide character in the ANSI code page, or nullopt when it has no
/// single-byte form (the CRT's wctomb: EILSEQ).
std::optional<std::string> wide_to_ansi(u16 unit) {
    u8 out[4] = {};
    constexpr u32 WC_NO_BEST_FIT_CHARS = 0x400;
    const auto r = codepage::wide_to_multi_byte(codepage::kCpAcp, WC_NO_BEST_FIT_CHARS, &unit, 1,
                                                out, sizeof(out), nullptr, true);
    if (!r.ok() || r.count == 0 || r.used_default) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(out), r.count);
}

u16 ansi_to_wide(u8 byte) {
    u16 wide = byte;
    (void)codepage::multi_byte_to_wide(codepage::kCpAcp, 0, &byte, 1, &wide, 1);
    return wide;
}

/// Per-DLL console-input state (each CRT keeps its own).
struct ConsoleInputState {
    std::mutex lock;
    std::deque<u32> pushback;          ///< _ungetch
    std::optional<u32> wide_pushback;  ///< _ungetwch
    std::optional<u32> pending;        ///< second value of an extended key
};

/// Modifier row of kGetchKeyTable: alt, then ctrl, then shift.
unsigned key_state(u32 control) {
    constexpr u32 RIGHT_ALT = 0x01, LEFT_ALT = 0x02, RIGHT_CTRL = 0x04, LEFT_CTRL = 0x08,
                  SHIFT = 0x10, ENHANCED = 0x100;
    unsigned state = 0;
    if (control & (RIGHT_ALT | LEFT_ALT)) state = 3;
    else if (control & (RIGHT_CTRL | LEFT_CTRL)) state = 2;
    else if (control & SHIFT) state = 1;
    if (control & ENHANCED) state += 4;
    return state;
}

/// What a key-down record yields to _getch, or nullopt when it is skipped.
/// first/second as kGetchKeyTable; `unit` is the character for uChar != 0.
struct KeyYield { bool is_char; u16 unit; u8 first; u8 second; };
std::optional<KeyYield> key_yield(const ConsoleManager::InputRecord& r, bool msvcrt) {
    if (r.event_type != 1 || !r.key_down) return std::nullopt;
    if (r.unicode_char != 0) return KeyYield{true, r.unicode_char, 0, 0};
    if (r.virtual_key == 0 || r.virtual_key >= 255) return std::nullopt;
    const u16 entry = kGetchKeyTable[msvcrt ? 0 : 1][key_state(r.control_key_state)][r.virtual_key - 1];
    if (entry == 0x7e7e) return std::nullopt;
    return KeyYield{false, 0, static_cast<u8>(entry >> 8), static_cast<u8>(entry & 0xFF)};
}

void write_console_text(const std::string& bytes) {
    int tty = ::open("/dev/tty", O_WRONLY | O_CLOEXEC);
    const bool own = tty >= 0;
    if (!own) tty = STDERR_FILENO;
    (void)!::write(tty, bytes.data(), bytes.size());
    if (own) ::close(tty);
}


// Reads {actime, modtime} as 32- or 64-bit time_t; nullopt for NULL.
struct Times { i64 actime; i64 modtime; };

/// What the text and console exports share: the objects they reach, the
/// fputc/fputwc handlers registered before them, and the console-input state.
/// Owned by every entry (append_rows' shared_ptr overload).
struct TextConsoleCtx {
    CrtStdioManager& mgr;
    capsule::Vfs& vfs;
    CrtMemoryManager& mem;
    CrtDataBlock& crt_data;
    const ExportHandler fputc_handler;
    const ExportHandler fputwc_handler;
    std::shared_ptr<ConsoleInputState> state;

    // The FILE* of standard stream @p index as this DLL publishes it.
    GuestAddr std_stream(Marshaler& m, u32 index) const {
        return CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt
            ? static_cast<GuestAddr>(crt_data.legacy_stream_addr(index, m.cpu_is_64bit()))
            : static_cast<GuestAddr>(crt_data.acrt_stream_addr(index));
    }
    // fputc(byte, stream) through the stream layer (text translation etc.).
    bool put_byte(Marshaler& m, u8 byte, GuestAddr stream) const {
        if (!fputc_handler) return false;
        bool ok = false;
        with_args(m, {byte, stream}, [&] {
            fputc_handler(m);
            ok = static_cast<u32>(m.cpu()->gpr.rax) != kEof;
        });
        return ok;
    }
    // Whether @p stream converts wide characters through the ANSI code page
    // (standard streams in text mode; text-mode files without ccs=).
    int ansi_text_stream(GuestAddr stream) const {
        const i32 index = stdio_standard_stream_index(crt_data, stream);
        if (index >= 0 && index <= 2)
            return std_descriptor(mgr, index).translation_mode == kStdModeText ? 1 : 0;
        auto it = stdio_arena().files.find(stream);
        if (it == stdio_arena().files.end()) return -1;
        return it->second.text_mode &&
               (it->second.encoding == VfsFile::Encoding::Acp ||
                it->second.encoding == VfsFile::Encoding::None) ? 1 : 0;
    }
    // fputwc semantics: ANSI text streams convert (EILSEQ when the character
    // has no single-byte form, nothing written); others write the unit.
    bool put_wide(Marshaler& m, u16 unit, GuestAddr stream) const {
        if (ansi_text_stream(stream) == 1) {
            const auto bytes = wide_to_ansi(unit);
            if (!bytes) { mem.set_errno(kEilseq); return false; }
            for (char c : *bytes) if (!put_byte(m, static_cast<u8>(c), stream)) return false;
            return true;
        }
        if (!fputwc_handler) return false;
        bool ok = false;
        with_args(m, {unit, stream}, [&] {
            fputwc_handler(m);
            ok = (static_cast<u32>(m.cpu()->gpr.rax) & 0xFFFFu) != kWeof;
        });
        return ok;
    }
    // fgetwc semantics on a stream: ANSI text streams read one byte through
    // the code page; others read a raw UTF-16 unit.
    u32 get_wide(GuestAddr stream) const {
        const i32 first = mgr.guest_fgetc(stream);
        if (first < 0) return kWeof;
        if (ansi_text_stream(stream) == 1) return ansi_to_wide(static_cast<u8>(first));
        const i32 second = mgr.guest_fgetc(stream);
        if (second < 0) return kWeof;
        return static_cast<u32>(first & 0xFF) | (static_cast<u32>(second & 0xFF) << 8);
    }
    bool invalid(u32 error) const {
        mem.set_errno(error);
        return mem.invalid_parameter();
    }
    bool attached() const {
        ConsoleManager* console = mgr.console_manager();
        return console != nullptr && console->is_attached();
    }
    u32 getch_core(bool wide) const {
        const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
        {
            std::lock_guard<std::mutex> guard(state->lock);
            if (wide && state->wide_pushback) {
                const u32 v = *state->wide_pushback;
                state->wide_pushback.reset();
                return v;
            }
            if (!wide && !state->pushback.empty()) {
                const u32 v = state->pushback.front();
                state->pushback.pop_front();
                return v;
            }
            if (state->pending) {
                const u32 v = *state->pending;
                state->pending.reset();
                return v;
            }
        }
        if (!attached()) return wide ? kWeof : kEof;
        ConsoleManager& console = *mgr.console_manager();
        for (;;) {
            std::vector<ConsoleManager::InputRecord> records;
            if (console.read_input(records, 1, false) == 0) return wide ? kWeof : kEof;
            const auto y = key_yield(records.front(), msvcrt);
            if (!y) continue;
            if (y->is_char) {
                if (wide) return y->unit;
                u8 out[4] = {};
                u16 unit = y->unit;
                const u32 cp = console.input_code_page() ? console.input_code_page()
                                                         : codepage::kOemCodePage;
                const auto r = codepage::wide_to_multi_byte(cp, 0, &unit, 1, out, sizeof(out),
                                                            nullptr, false);
                if (!r.ok() || r.count == 0) continue;
                if (r.count > 1) {
                    std::lock_guard<std::mutex> guard(state->lock);
                    state->pending = out[1];
                }
                return out[0];
            }
            if (y->first == 0 || y->first == 0xE0) {
                std::lock_guard<std::mutex> guard(state->lock);
                state->pending = y->second;
            }
            return y->first;
        }
    }
    // Apply @p times (nullopt = now) to an open VFS handle; returns errno or 0.
    u32 apply_times(capsule::FileHandle handle, const std::optional<Times>& times) const;
};

// ---- _chsize_s / _futime / _utime ----------------------------------------
//
// _chsize_s(fd, __int64 size): an unknown fd -> EBADF, a negative size ->
// EINVAL (both through the handler, returned and in errno); a descriptor
// opened without write access -> EACCES (no handler). Growth fills with
// zeros. _futime*(fd, times): unknown fd -> EBADF through the handler, a
// read-only descriptor -> EINVAL. _utime*(path, times): NULL path ->
// EINVAL through the handler; missing -> ENOENT; a directory or a
// read-only file -> EACCES. A negative actime or modtime -> EINVAL. NULL
// times means now. msvcrt.dll's legacy _utime / _wutime / utime / _futime
// take the ABI's time_t (32-bit on x86).
//
// ucrtbase stores the times exactly. msvcrt.dll goes through the local
// time of each value and back with the CURRENT local offset
// (LocalFileTimeToFileTime), so a value whose DST state differs from
// today's lands an hour off (measured: 2001-09-09 stored +3600 in
// November, Mountain time). Vitreo reproduces that with the host zone.

LowIoFd* descriptor(i32 fd) {
    auto it = stdio_arena().descriptors.find(fd);
    if (it != stdio_arena().descriptors.end()) return &it->second;
    if (fd >= 0 && fd <= 2) {
        // The standard descriptors live in their own table and are not
        // VFS files; size and time changes on them are not modelled.
        static std::once_flag once;
        std::call_once(once, [] {
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!_chsize_s/_futime: "
                                 "standard descriptor 0-2 (reported as EBADF)\n");
        });
    }
    return nullptr;
}
bool writable(const LowIoFd& d) {
    return d.win32_access == 0 || (d.win32_access & 0x40000000u) != 0;
}
std::optional<Times> read_times(Marshaler& m, GuestAddr at, bool is32) {
    if (at == 0) return std::nullopt;
    if (is32) {
        return Times{static_cast<i32>(m.read_u32(at).value_or(0)),
                     static_cast<i32>(m.read_u32(at + 4).value_or(0))};
    }
    return Times{static_cast<i64>(m.read_u64(at).value_or(0)),
                 static_cast<i64>(m.read_u64(at + 8).value_or(0))};
}
// The value msvcrt.dll ends up storing for @p t (see above).
i64 stored_time(i64 t) {
    if (CrtDllFlavorScope::current() != CrtDllFlavor::Msvcrt) return t;
    const auto at = static_cast<std::time_t>(t);
    const std::time_t now = std::time(nullptr);
    std::tm then_tm{}, now_tm{};
    if (localtime_r(&at, &then_tm) == nullptr || localtime_r(&now, &now_tm) == nullptr) return t;
    return t + static_cast<i64>(then_tm.tm_gmtoff) - static_cast<i64>(now_tm.tm_gmtoff);
}

u32 TextConsoleCtx::apply_times(capsule::FileHandle handle,
                                const std::optional<Times>& times) const {
    i64 actime = 0, modtime = 0;
    if (times) {
        if (times->actime < 0 || times->modtime < 0) return EINVAL_LOWIO;
        actime = stored_time(times->actime);
        modtime = stored_time(times->modtime);
    } else {
        actime = modtime = static_cast<i64>(std::time(nullptr));
    }
    return vfs.set_file_times(handle, actime, modtime).is_ok() ? 0u : EINVAL_LOWIO;
}

// ---- standard-stream character I/O -------------------------------------------

// int putc(int c, FILE* stream): fputc, with the NULL-stream validation
// (EINVAL through the handler, EOF).
void crt_putc(Marshaler& m, TextConsoleCtx& c) {
    if (m.arg_ptr(1) == 0) {
        if (!c.invalid(EINVAL_LOWIO)) return;
        m.set_return(kEof);
        return;
    }
    if (c.fputc_handler) c.fputc_handler(m);
}

// int getchar(void): fgetc(stdin).
void crt_getchar(Marshaler& m, TextConsoleCtx& c) {
    m.set_return(static_cast<u32>(c.mgr.guest_fgetc(c.std_stream(m, 0))));
}

// char* gets(char* buffer)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/gets-getws
// Reads stdin up to the first '\n', stores the line without it, and returns
// buffer; NULL buffer: the invalid-parameter handler, then NULL / EINVAL. End
// of file before any character, or a read error: NULL with the buffer
// untouched; a last line without '\n' is returned (msvcrt_ioinfo_probe gets
// rows: "line one\r\n" reads "line one" in text mode, "line two" at EOF
// reads "line two", the next call NULL).
void crt_gets(Marshaler& m, TextConsoleCtx& c) {
    const GuestAddr buffer = m.arg_ptr(0);
    if (buffer == 0) {
        if (!c.invalid(EINVAL_LOWIO)) return;
        m.set_return(0);
        return;
    }
    const GuestAddr stream = c.std_stream(m, 0);
    std::vector<u8> line;
    for (;;) {
        const i32 ch = c.mgr.guest_fgetc(stream);
        if (ch < 0) {
            if (line.empty()) { m.set_return(0); return; }
            break;
        }
        if (ch == '\n') break;
        line.push_back(static_cast<u8>(ch));
    }
    line.push_back(0);
    if (m.memory().write_bytes(buffer, line.data(), line.size()).is_err()) {
        (void)m.raise_access_violation(true, buffer);
        return;
    }
    m.set_return(buffer);
}

// wint_t getwchar(void) / _fgetwchar(void): fgetwc(stdin).
void crt_getwchar(Marshaler& m, TextConsoleCtx& c) {
    m.set_return(c.get_wide(c.std_stream(m, 0)));
}

// wint_t putwchar(wchar_t) / _fputwchar(wchar_t): fputwc(c, stdout).
void crt_putwchar(Marshaler& m, TextConsoleCtx& c) {
    const auto unit = static_cast<u16>(m.arg(0));
    m.set_return(c.put_wide(m, unit, c.std_stream(m, 1)) ? unit : kWeof);
}

// int fputws(const wchar_t* s, FILE* stream): 0, or WEOF at the first
// character that fails (the ones before it stay written). NULL string or
// stream: EINVAL through the handler, WEOF.
void crt_fputws(Marshaler& m, TextConsoleCtx& c) {
    const GuestAddr s = m.arg_ptr(0);
    const GuestAddr stream = m.arg_ptr(1);
    if (s == 0 || stream == 0) {
        if (!c.invalid(EINVAL_LOWIO)) return;
        m.set_return(kWeof);
        return;
    }
    for (u64 i = 0;; ++i) {
        const u16 unit = m.read_u16(s + 2 * i).value_or(0);
        if (unit == 0) break;
        if (!c.put_wide(m, unit, stream)) { m.set_return(kWeof); return; }
    }
    m.set_return(0);
}

// int _putws(const wchar_t* s): fputws(s, stdout) then L'\n'.
void crt_putws(Marshaler& m, TextConsoleCtx& c) {
    const GuestAddr s = m.arg_ptr(0);
    if (s == 0) {
        if (!c.invalid(EINVAL_LOWIO)) return;
        m.set_return(kWeof);
        return;
    }
    const GuestAddr out = c.std_stream(m, 1);
    for (u64 i = 0;; ++i) {
        const u16 unit = m.read_u16(s + 2 * i).value_or(0);
        if (unit == 0) break;
        if (!c.put_wide(m, unit, out)) { m.set_return(kWeof); return; }
    }
    m.set_return(c.put_wide(m, u'\n', out) ? 0u : kWeof);
}

// wchar_t* fgetws(wchar_t* buf, int n, FILE* stream): reads up to n - 1
// characters, through the first '\n'; NULL when the stream ends first.
// NULL buffer (n > 0), n < 0 or a NULL stream: EINVAL through the
// handler; n == 0 returns NULL without touching anything.
void crt_fgetws(Marshaler& m, TextConsoleCtx& c) {
    const GuestAddr buf = m.arg_ptr(0);
    const auto n = static_cast<i32>(static_cast<u32>(m.arg(1)));
    const GuestAddr stream = m.arg_ptr(2);
    if ((buf == 0 && n != 0) || n < 0 || stream == 0) {
        if (!c.invalid(EINVAL_LOWIO)) return;
        m.set_return(0);
        return;
    }
    if (n == 0) { m.set_return(0); return; }
    i32 count = 0;
    while (count < n - 1) {
        const u32 unit = c.get_wide(stream);
        if (unit == kWeof) break;
        (void)m.write_u16(buf + 2ull * static_cast<u32>(count), static_cast<u16>(unit));
        ++count;
        if (unit == u'\n') break;
    }
    if (count == 0) { m.set_return(0); return; }
    (void)m.write_u16(buf + 2ull * static_cast<u32>(count), 0);
    m.set_return(buf);
}

// void perror(const char* s) / _wperror(const wchar_t* s): to stderr,
// "s: <message for errno>\n", or just the message for NULL or "".
// _wperror converts s through the ANSI code page first; a character with
// no single-byte form sets EILSEQ and nothing is written.
template <bool Wide>
void crt_perror(Marshaler& m, TextConsoleCtx& ctx) {
    const GuestAddr s = m.arg_ptr(0);
    std::string prefix;
    if (s != 0) {
        for (u64 i = 0;; ++i) {
            if (Wide) {
                const u16 unit = m.read_u16(s + 2 * i).value_or(0);
                if (unit == 0) break;
                const auto bytes = wide_to_ansi(unit);
                if (!bytes) { ctx.mem.set_errno(kEilseq); return; }
                prefix += *bytes;
            } else {
                const u8 byte = m.read_u8(s + i).value_or(0);
                if (byte == 0) break;
                prefix.push_back(static_cast<char>(byte));
            }
        }
    }
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    std::string text = prefix.empty() ? std::string() : prefix + ": ";
    text += crt_errno_message(static_cast<i32>(ctx.mem.get_errno()), msvcrt);
    text += "\n";
    const GuestAddr err = ctx.std_stream(m, 2);
    for (char c : text) if (!ctx.put_byte(m, static_cast<u8>(c), err)) break;
}

// ---- console input ---------------------------------------------------------
//
// _getch reads CONIN$, never stdin. Key-down KEY_EVENTs only (key-up and
// other events are dropped; the repeat count is ignored). A record with a
// character returns it -- _getch converts it to the console input code
// page, _getwch returns the UTF-16 unit. A record with uChar 0 is looked
// up in kGetchKeyTable (generated from the probe's "k" rows): one value,
// or 0/0xE0 now and the second value on the next call; keys the table
// does not list are skipped. Without a console: EOF / WEOF.
// _ungetch: msvcrt.dll keeps one byte (a second push-back fails with EOF);
// ucrtbase queues every push-back, keeps the whole int and returns them
// first-in first-out. _ungetwch (both DLLs) keeps one value, stored and
// returned as its low byte; WEOF fails. _kbhit peeks without consuming.

// _getch / _getche / _getwch / _getwche.
template <bool Wide, bool Echo>
void crt_getch(Marshaler& m, TextConsoleCtx& c) {
    const u32 value = c.getch_core(Wide);
    if (Echo && value != (Wide ? kWeof : kEof) && value != 0 && value != 0xE0) {
        if (Wide) {
            u16 unit = static_cast<u16>(value);
            u8 out[4] = {};
            const auto r = codepage::wide_to_multi_byte(codepage::kCpUtf8, 0, &unit, 1,
                                                        out, sizeof(out), nullptr, false);
            write_console_text(std::string(reinterpret_cast<char*>(out), r.count));
        } else {
            write_console_text(std::string(1, static_cast<char>(value)));
        }
    }
    m.set_return(value);
}

void crt_kbhit(Marshaler& m, TextConsoleCtx& c) {
    {
        std::lock_guard<std::mutex> guard(c.state->lock);
        if (!c.state->pushback.empty() || c.state->pending) { m.set_return(1); return; }
    }
    if (!c.attached()) { m.set_return(0); return; }
    const bool msvcrt = CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt;
    std::vector<ConsoleManager::InputRecord> records;
    ConsoleManager& console = *c.mgr.console_manager();
    const u32 n = console.read_input(records, std::max<u32>(console.pending_input_events(), 1), true);
    for (u32 i = 0; i < n; ++i) {
        if (key_yield(records[i], msvcrt)) { m.set_return(1); return; }
    }
    m.set_return(0);
}

void crt_ungetch(Marshaler& m, TextConsoleCtx& ctx) {
    const auto c = static_cast<i32>(static_cast<u32>(m.arg(0)));
    if (c == -1) { m.set_return(kEof); return; }
    std::lock_guard<std::mutex> guard(ctx.state->lock);
    if (CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt) {
        if (!ctx.state->pushback.empty()) { m.set_return(kEof); return; }
        ctx.state->pushback.push_back(static_cast<u32>(c) & 0xFFu);
        m.set_return(static_cast<u32>(c) & 0xFFu);
        return;
    }
    ctx.state->pushback.push_back(static_cast<u32>(c));
    m.set_return(static_cast<u32>(c));
}

void crt_ungetwch(Marshaler& m, TextConsoleCtx& ctx) {
    const u32 c = static_cast<u32>(m.arg(0)) & 0xFFFFu;
    std::lock_guard<std::mutex> guard(ctx.state->lock);
    if (c == kWeof || ctx.state->wide_pushback) { m.set_return(kWeof); return; }
    ctx.state->wide_pushback = c & 0xFFu;
    m.set_return(c & 0xFFu);
}

// wint_t _putwch(wchar_t): the character on the console; WEOF without one.
void crt_putwch(Marshaler& m, TextConsoleCtx& c) {
    u16 unit = static_cast<u16>(m.arg(0));
    if (!c.attached()) { m.set_return(kWeof); return; }
    u8 out[4] = {};
    const auto r = codepage::wide_to_multi_byte(codepage::kCpUtf8, 0, &unit, 1, out,
                                                sizeof(out), nullptr, false);
    write_console_text(std::string(reinterpret_cast<char*>(out), r.count));
    m.set_return(unit);
}

void crt_chsize_s(Marshaler& m, TextConsoleCtx& c) {
    const auto fd = static_cast<i32>(static_cast<u32>(m.arg(0)));
    const i64 size = m.cpu_is_64bit()
        ? static_cast<i64>(m.arg(1))
        : static_cast<i64>(static_cast<u64>(static_cast<u32>(m.arg(1))) |
                           (static_cast<u64>(static_cast<u32>(m.arg(2))) << 32));
    LowIoFd* d = descriptor(fd);
    if (d == nullptr) {
        if (!c.invalid(EBADF_VALUE)) return;
        m.set_return(EBADF_VALUE);
        return;
    }
    if (size < 0) {
        if (!c.invalid(EINVAL_LOWIO)) return;
        m.set_return(EINVAL_LOWIO);
        return;
    }
    if (!writable(*d)) {
        c.mem.set_errno(EACCES_LOWIO);
        m.set_return(EACCES_LOWIO);
        return;
    }
    if (c.vfs.truncate(d->handle, static_cast<u64>(size)).is_err()) {
        c.mem.set_errno(EACCES_LOWIO);
        m.set_return(EACCES_LOWIO);
        return;
    }
    m.set_return(0);
}

// _futime32 / _futime64 / _futime. Width 0 = the ABI's time_t.
template <int Width>
void crt_futime(Marshaler& m, TextConsoleCtx& c) {
    const auto fd = static_cast<i32>(static_cast<u32>(m.arg(0)));
    const bool is32 = Width == 32 || (Width == 0 && !m.cpu_is_64bit());
    LowIoFd* d = descriptor(fd);
    if (d == nullptr) {
        if (!c.invalid(EBADF_VALUE)) return;
        m.set_return(kEof);
        return;
    }
    const auto times = read_times(m, m.arg_ptr(1), is32);
    if (!writable(*d)) { c.mem.set_errno(EINVAL_LOWIO); m.set_return(kEof); return; }
    const u32 error = c.apply_times(d->handle, times);
    if (error != 0) { c.mem.set_errno(error); m.set_return(kEof); return; }
    m.set_return(0);
}

// _utime32 / _utime64 / _wutime32 / _wutime64 / _utime / _wutime / utime.
// Width 0 = the ABI's time_t.
template <int Width, bool Wide>
void crt_utime(Marshaler& m, TextConsoleCtx& c) {
    const GuestAddr path_ptr = m.arg_ptr(0);
    const bool is32 = Width == 32 || (Width == 0 && !m.cpu_is_64bit());
    if (path_ptr == 0) {
        if (!c.invalid(EINVAL_LOWIO)) return;
        m.set_return(kEof);
        return;
    }
    const auto times = read_times(m, m.arg_ptr(1), is32);
    if (times && (times->actime < 0 || times->modtime < 0)) {
        c.mem.set_errno(EINVAL_LOWIO);
        m.set_return(kEof);
        return;
    }
    auto path = Wide ? m.read_wide_string(path_ptr) : m.read_ansi_string(path_ptr);
    if (path.is_err()) { c.mem.set_errno(ENOENT_LOWIO); m.set_return(kEof); return; }
    // A directory cannot be opened for writing: EACCES.
    if (auto st = c.vfs.stat(path.value());
        st.is_ok() && (static_cast<u32>(st.value().attributes) & 0x10u) != 0) {
        c.mem.set_errno(EACCES_LOWIO);
        m.set_return(kEof);
        return;
    }
    auto opened = c.vfs.open(path.value(), capsule::AccessMode::Write,
                             capsule::ShareMode::ReadWrite,
                             capsule::CreationDisposition::OpenExisting);
    if (opened.is_err()) {
        using capsule::VfsError;
        const VfsError e = opened.error();
        const bool missing = e == VfsError::FileNotFound || e == VfsError::PathNotFound ||
                             e == VfsError::DriveNotMounted || e == VfsError::InvalidPath;
        c.mem.set_errno(missing ? ENOENT_LOWIO : EACCES_LOWIO);
        m.set_return(kEof);
        return;
    }
    const u32 error = c.apply_times(opened.value(), times);
    (void)c.vfs.close(opened.value());
    if (error != 0) { c.mem.set_errno(error); m.set_return(kEof); return; }
    m.set_return(0);
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<TextConsoleCtx> kTextConsoleExports[] = {
    row<TextConsoleCtx, crt_putc>("putc", 0, 0),
    row<TextConsoleCtx, crt_getchar>("getchar", 0, 0),
    row<TextConsoleCtx, crt_gets>("gets", 0, 0),
    row<TextConsoleCtx, crt_getwchar>("getwchar", 0, 0),
    row<TextConsoleCtx, crt_getwchar>("_fgetwchar", 0, 0),
    row<TextConsoleCtx, crt_putwchar>("putwchar", 0, 0),
    row<TextConsoleCtx, crt_putwchar>("_fputwchar", 0, 0),
    row<TextConsoleCtx, crt_fputws>("fputws", 0, 0),
    row<TextConsoleCtx, crt_putws>("_putws", 0, 0),
    row<TextConsoleCtx, crt_fgetws>("fgetws", 0, 0),
    row<TextConsoleCtx, crt_perror<false>>("perror", 0, 0),
    row<TextConsoleCtx, crt_perror<true>>("_wperror", 0, 0),
    row<TextConsoleCtx, crt_getch<false, false>>("_getch", 0, 0),
    row<TextConsoleCtx, crt_getch<false, true>>("_getche", 0, 0),
    row<TextConsoleCtx, crt_getch<true, false>>("_getwch", 0, 0),
    row<TextConsoleCtx, crt_getch<true, true>>("_getwche", 0, 0),
    row<TextConsoleCtx, crt_kbhit>("_kbhit", 0, 0),
    row<TextConsoleCtx, crt_ungetch>("_ungetch", 0, 0),
    row<TextConsoleCtx, crt_ungetwch>("_ungetwch", 0, 0),
    row<TextConsoleCtx, crt_putwch>("_putwch", 0, 0),
    row<TextConsoleCtx, crt_chsize_s>("_chsize_s", 0, 0),
    row<TextConsoleCtx, crt_futime<32>>("_futime32", 0, 0),
    row<TextConsoleCtx, crt_futime<64>>("_futime64", 0, 0),
    row<TextConsoleCtx, crt_futime<0>>("_futime", 0, 0),
    row<TextConsoleCtx, crt_utime<32, false>>("_utime32", 0, 0),
    row<TextConsoleCtx, crt_utime<64, false>>("_utime64", 0, 0),
    row<TextConsoleCtx, crt_utime<32, true>>("_wutime32", 0, 0),
    row<TextConsoleCtx, crt_utime<64, true>>("_wutime64", 0, 0),
    row<TextConsoleCtx, crt_utime<0, false>>("_utime", 0, 0),
    row<TextConsoleCtx, crt_utime<0, true>>("_wutime", 0, 0),
    row<TextConsoleCtx, crt_utime<0, false>>("utime", 0, 0),
};

} // namespace

void add_crt_stdio_text_console_exports(DllExports& exports, const StdioContext& ctx) {
    const ExportHandler* fputc_h = find_handler(exports, "fputc");
    const ExportHandler* fputwc_h = find_handler(exports, "fputwc");
    const ExportHandler fputc_handler = fputc_h ? *fputc_h : ExportHandler{};
    const ExportHandler fputwc_handler = fputwc_h ? *fputwc_h : ExportHandler{};

    auto shared = std::make_shared<TextConsoleCtx>(TextConsoleCtx{
        ctx.mgr, ctx.vfs, ctx.memory_manager, ctx.crt_data, fputc_handler, fputwc_handler,
        std::make_shared<ConsoleInputState>()});
    append_rows(exports, kTextConsoleExports, std::move(shared));
}

} // namespace vitreo::winapi::crt_stdio_internal

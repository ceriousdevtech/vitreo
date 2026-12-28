// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_char_registration.cpp
/// @brief Single-character and wide-character stream exports: setvbuf, fgetwc,
/// _cputs, _filbuf, _flsbuf, setbuf, getwc and putwc.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/system/ntdll/io/file.hpp"

#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <span>
#include <unistd.h>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

// wint_t's end-of-file value, shared by the fgetwc/fputwc/getwc/putwc family.
constexpr u32 WEOF_VALUE = 0xFFFF;

} // namespace

namespace {

// int setvbuf(FILE*, char* buffer, int mode, size_t size)
//
// Vitreo's streams write straight through to the VFS, so there is no
// buffering to configure; the call succeeds for the modes the CRT accepts
// and fails for anything else, which is what a caller can observe.
/// Vitreo's streams write through; what the guest can see of its choice is
/// whether a flush has work (stdio_stream_has_flush).
void set_stream_buffered(StdioContext& c, GuestAddr stream, bool buffered) {
    const i32 index = stdio_standard_stream_index(c.crt_data, stream);
    if (index >= 0) {
        std_descriptor(c.mgr, index).buffered = buffered;
        return;
    }
    const auto it = stdio_arena().files.find(stream);
    if (it != stdio_arena().files.end()) it->second.unbuffered = !buffered;
}

void crt_setvbuf(Marshaler& m, StdioContext& c) {
    const GuestAddr stream = m.arg_ptr(0);
    (void)m.arg(1);
    const auto mode = static_cast<i32>(m.arg(2));
    constexpr i32 IOFBF = 0, IOLBF = 64, IONBF = 4;
    if (mode != IOFBF && mode != IOLBF && mode != IONBF) {
        m.set_return(0xFFFFFFFFu);
        return;
    }
    set_stream_buffered(c, stream, mode != IONBF);
    m.set_return(0);
}

// wint_t fgetwc(FILE*) / fputwc(wchar_t, FILE*) / ungetwc(wint_t, FILE*)
//
// Vitreo's streams are byte streams; the wide forms transfer one UTF-16
// code unit built from two bytes, matching the CRT's binary-mode behaviour.
void crt_fgetwc(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    const GuestAddr fp = m.arg_ptr(0);
    if (FILE* host_file = host_standard_stream(fp)) {
        const int ch = stdio_host_call([&] { return ::fgetc(host_file); });
        m.set_return(ch < 0 ? WEOF_VALUE : static_cast<u32>(ch));
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) { m.set_return(WEOF_VALUE); return; }
    u8 bytes[2] = {0, 0};
    // A HANDLE stream reads through its buffers (a seek cannot rewind a
    // pipe); a file stream reads at its logical position.
    auto result = stream_is_kernel(it->second)
        ? Result<usize, capsule::VfsError>::ok(
              stdio_vfs_read_translated(vfs, it->second, std::span<u8>(bytes, 2)))
        : stream_read(vfs, it->second, std::span<u8>(bytes, 2));
    if (result.is_err() || result.value() < 2) {
        m.set_return(WEOF_VALUE);
        return;
    }
    m.set_return(static_cast<u32>(bytes[0]) |
                 (static_cast<u32>(bytes[1]) << 8));
}

void crt_fputwc(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    const auto ch = static_cast<u16>(m.arg(0));
    const GuestAddr fp = m.arg_ptr(1);
    if (FILE* host_file = host_standard_stream(fp)) {
        // Narrow to the host stream; ASCII passes through unchanged.
        stdio_host_call([&] { return ::fputc(ch < 0x80 ? static_cast<int>(ch) : '?', host_file); });
        m.set_return(ch);
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) { m.set_return(WEOF_VALUE); return; }
    const u8 bytes[2] = {static_cast<u8>(ch & 0xFF),
                         static_cast<u8>((ch >> 8) & 0xFF)};
    auto result = stream_write(vfs, it->second, std::span<const u8>(bytes, 2));
    m.set_return(result.is_ok() ? ch : WEOF_VALUE);
}

void crt_ungetwc(Marshaler& m, StdioContext& c) {
    capsule::Vfs& vfs = c.vfs;
    const auto ch = static_cast<u16>(m.arg(0));
    const GuestAddr fp = m.arg_ptr(1);
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end() || ch == WEOF_VALUE) {
        m.set_return(WEOF_VALUE);
        return;
    }
    // Push back by rewinding one code unit, which is what a byte stream
    // can offer; the CRT guarantees only one pushback.
    if (stream_is_kernel(it->second)) {
        // No position to move back on a pipe: the unit goes in front of
        // the buffered input.
        VfsFile& vf = it->second;
        const u8 unit[2] = {static_cast<u8>(ch & 0xFF), static_cast<u8>(ch >> 8)};
        vf.read_ahead.erase(vf.read_ahead.begin(),
                            vf.read_ahead.begin() + static_cast<std::ptrdiff_t>(vf.read_ahead_pos));
        vf.read_ahead.insert(vf.read_ahead.begin(), unit, unit + 2);
        vf.read_ahead_pos = 0;
        set_stream_eof(vf, false);
        m.set_return(ch);
        return;
    }
    auto result = vfs.seek(stream_handle(vfs, it->second), -2,
                           capsule::SeekOrigin::Current);
    m.set_return(result.is_ok() ? ch : WEOF_VALUE);
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioWideExports[] = {
    row<StdioContext, crt_setvbuf>("setvbuf", 0, 0),
    row<StdioContext, crt_fgetwc>("fgetwc", 0, 0),
    row<StdioContext, crt_fputwc>("fputwc", 0, 0),
    row<StdioContext, crt_ungetwc>("ungetwc", 0, 0),
};

} // namespace

/// setvbuf, fgetwc, fputwc and ungetwc.
void add_crt_stdio_wide_exports(DllExports& exports, const StdioContext& ctx) {
    // Owned by every entry (append_rows' shared_ptr overload).
    const auto shared = std::make_shared<StdioContext>(ctx);
    append_rows(exports, kStdioWideExports, shared);

    // The fprintf family (UCRT __stdio_common_vf*printf* and msvcrt's
    // fprintf/printf/fwprintf/... exports) is registered below, after the
    // stream helpers it writes through.
}

namespace {

// int _cputs(const char* str)
//
// Learn: writes to the console (CONOUT$), not to stdout -- so redirecting
// stdout leaves _cputs visible on the console. On the Mac host that is
// the controlling tty (/dev/tty), not fileno(stdout).
void crt_cputs(Marshaler& m) {
    const GuestAddr str_ptr = m.arg_ptr(0);
    if (str_ptr == 0) {
        m.set_return(0xFFFFFFFFu);
        return;
    }
    auto text = m.read_ansi_string(str_ptr);
    if (text.is_err()) {
        m.set_return(0xFFFFFFFFu);
        return;
    }
    const auto& s = text.value();
    int tty = ::open("/dev/tty", O_WRONLY | O_CLOEXEC);
    if (tty < 0) {
        // No controlling tty (rare for interactive guests): fall back to
        // stderr so the bytes are not lost into a redirected stdout.
        tty = STDERR_FILENO;
        const auto written = ::write(tty, s.data(), s.size());
        m.set_return(written < 0 ? 0xFFFFFFFFu : 0u);
        return;
    }
    const auto written = ::write(tty, s.data(), s.size());
    ::close(tty);
    m.set_return(written < 0 ? 0xFFFFFFFFu : 0u);
}

// int _putch(int c)
//
// Learn: writes the character to the console without buffering and
// returns c, or EOF on failure. msvcrt writes the low byte and returns
// it as an unsigned char (crt_legacy_exports_probe: 'A' -> 65, 0x141 ->
// 65, -1 -> 255). Same console as _cputs.
void crt_putch(Marshaler& m) {
    const auto byte = static_cast<unsigned char>(m.arg(0) & 0xFFu);
    int tty = ::open("/dev/tty", O_WRONLY | O_CLOEXEC);
    const bool own_tty = tty >= 0;
    if (!own_tty) tty = STDERR_FILENO;
    const auto written = ::write(tty, &byte, 1);
    if (own_tty) ::close(tty);
    m.set_return(written == 1 ? static_cast<u32>(byte) : 0xFFFFFFFFu);
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<void> kStdioCputsExports[] = {
    row<void, crt_cputs>("_cputs", 0, 0),
    row<void, crt_putch>("_putch", 0, 0),
};

} // namespace

/// _cputs.
void add_crt_stdio_cputs_exports(DllExports& exports, const StdioContext& /*ctx*/) {
    append_rows(exports, kStdioCputsExports);
}

namespace {

// ---- legacy getc/putc out-of-line helpers -------------------------------
//
// MSVC's <stdio.h> expands getc/putc inline and falls back to _filbuf /
// _flsbuf when the (unused here) FILE buffer runs dry. Vitreo's streams are
// unbuffered, so every getc/putc lands in these, which makes them
// important rather than a corner case.

constexpr u32 EOF_VALUE = 0xFFFFFFFFu;

// int _filbuf(FILE*)
void crt_filbuf(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    auto vfs_read_translated = [&vfs](VfsFile& vf, std::span<u8> dst) -> usize {
        return stdio_vfs_read_translated(vfs, vf, dst);
    };
    const GuestAddr fp = m.arg_ptr(0);
    if (FILE* host_file = host_standard_stream(fp)) {
        m.set_return(static_cast<u32>(stdio_host_call([&] { return ::fgetc(host_file); })));
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) {
        m.set_return(EOF_VALUE);
        return;
    }
    u8 ch = 0;
    const usize n = vfs_read_translated(it->second,
                                        std::span<u8>(&ch, 1));
    m.set_return(n == 0 ? EOF_VALUE : static_cast<u64>(ch));
}

// int _flsbuf(int c, FILE*)
void crt_flsbuf(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    auto vfs_write_translated = [&vfs](VfsFile& vf, std::span<const u8> src) -> usize {
        return stdio_vfs_write_translated(vfs, vf, src);
    };
    const auto ch = static_cast<u8>(m.arg(0) & 0xFF);
    const GuestAddr fp = m.arg_ptr(1);
    if (FILE* host_file = host_standard_stream(fp)) {
        m.set_return(static_cast<u32>(stdio_host_call([&] { return ::fputc(ch, host_file); })));
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) {
        m.set_return(EOF_VALUE);
        return;
    }
    const usize n = vfs_write_translated(
        it->second, std::span<const u8>(&ch, 1));
    m.set_return(n != 0 ? static_cast<u64>(ch) : EOF_VALUE);
}

// ---- setbuf -------------------------------------------------------------
//
// void setbuf(FILE*, char*) -- equivalent to setvbuf(f, buf, buf ? _IOFBF
// : _IONBF, BUFSIZ). Vitreo's streams write through to the VFS on every
// call, so the guest's buffer is never used; the observable contract
// (data reaching the file) is stronger than what buffering would give and
// setbuf returns void, so there is nothing to report.
void crt_setbuf(Marshaler& m, StdioContext& c) {
    // Learn setbuf: setvbuf(stream, buffer, buffer ? _IOFBF : _IONBF, BUFSIZ)
    set_stream_buffered(c, m.arg_ptr(0), m.arg_ptr(1) != 0);
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioLegacyCharExports[] = {
    row<StdioContext, crt_filbuf>("_filbuf", 0, 0),
    row<StdioContext, crt_flsbuf>("_flsbuf", 0, 0),
    row<StdioContext, crt_setbuf>("setbuf", 0, 0),
};

} // namespace

/// _filbuf, _flsbuf and setbuf.
void add_crt_stdio_legacy_char_exports(DllExports& exports, const StdioContext& ctx) {
    // Owned by every entry (append_rows' shared_ptr overload).
    const auto shared = std::make_shared<StdioContext>(ctx);
    append_rows(exports, kStdioLegacyCharExports, shared);
}

namespace {

// ---- getwc / putwc ------------------------------------------------------
//
// The narrow streams underneath are byte streams, so in the CRT's default
// (single-byte "C") locale a wide character is one byte widened, which is
// exactly what fgetwc/fputwc do on an unoriented stream.
void crt_getwc(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    auto vfs_read_translated = [&vfs](VfsFile& vf, std::span<u8> dst) -> usize {
        return stdio_vfs_read_translated(vfs, vf, dst);
    };
    const GuestAddr fp = m.arg_ptr(0);
    if (FILE* host_file = host_standard_stream(fp)) {
        const int ch = stdio_host_call([&] { return ::fgetc(host_file); });
        m.set_return(ch == EOF ? WEOF_VALUE : static_cast<u32>(ch));
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) {
        m.set_return(WEOF_VALUE);
        return;
    }
    u8 ch = 0;
    const usize n = vfs_read_translated(it->second,
                                        std::span<u8>(&ch, 1));
    m.set_return(n == 0 ? WEOF_VALUE : static_cast<u64>(ch));
}

void crt_putwc(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    const auto wide = static_cast<u16>(m.arg(0) & 0xFFFF);
    const GuestAddr fp = m.arg_ptr(1);
    if (wide > 0xFF) {
        // Outside the single-byte locale there is no correct narrowing.
        VITREO_TRACE("[crt] putwc: U+%04X not representable in the "
                     "\"C\" locale\n", wide);
        m.set_return(WEOF_VALUE);
        return;
    }
    const auto ch = static_cast<u8>(wide);
    if (FILE* host_file = host_standard_stream(fp)) {
        const int written = stdio_host_call([&] { return ::fputc(ch, host_file); });
        m.set_return(written == EOF ? WEOF_VALUE : wide);
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) {
        m.set_return(WEOF_VALUE);
        return;
    }
    auto res = stream_write(vfs, it->second, std::span<const u8>(&ch, 1));
    m.set_return(res.is_ok() && res.value() != 0 ? wide : WEOF_VALUE);
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioGetwcExports[] = {
    row<StdioContext, crt_getwc>("getwc", 0, 0),
    row<StdioContext, crt_putwc>("putwc", 0, 0),
};

} // namespace

/// getwc and putwc.
void add_crt_stdio_getwc_exports(DllExports& exports, const StdioContext& ctx) {
    // Owned by every entry (append_rows' shared_ptr overload).
    const auto shared = std::make_shared<StdioContext>(ctx);
    append_rows(exports, kStdioGetwcExports, shared);
}

} // namespace vitreo::winapi::crt_stdio_internal

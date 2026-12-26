// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_fprintf_registration.cpp
/// @brief The fprintf family: UCRT __stdio_common_vf*printf* and msvcrt.dll's
/// fprintf/printf/wprintf exports.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/io/crt_printf.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/system/ntdll/nls/codepage_convert.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/system/ntdll/io/file.hpp"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

// ---- formatted output to a stream: the fprintf family ---------------------
//
// crt_printf runs the output processor (crt_printf.hpp); these write what
// it produced. UCRT common_vfprintf (ucrt/stdio/output.cpp) rejects a null
// stream or format with EINVAL; the result is the processor's character
// count, or -1 when the stream write fails. Text-mode streams translate LF
// to CR-LF (Learn fopen); the count is of formatted characters, not bytes.
//
// A wide call's characters are encoded the way the stream stores them:
// UTF-16LE or UTF-8 (fopen ccs=) or the ANSI code page, where an
// unmappable character fails after the prefix is written (UCRT fwprintf
// on a text stream, crt_ucrt_io_probe vfwprintf_text).
//
// (was the registrar's write_formatted lambda; its captures come from @p c.)
int write_formatted(StdioContext& c, GuestAddr fp, const std::vector<u16>& units, bool wide,
                    int result, crt_printf::Flavor flavor) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtMemoryManager& memory_manager = c.memory_manager;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    auto vfs_write_translated = [&vfs](VfsFile& vf, std::span<const u8> src) -> usize {
        return stdio_vfs_write_translated(vfs, vf, src);
    };
    std::string narrow;
    if (wide) {
        narrow = utf16_to_utf8(units.data(), static_cast<int>(units.size()));
    } else {
        narrow.reserve(units.size());
        for (u16 unit : units) narrow.push_back(static_cast<char>(unit));
    }
    if (FILE* host_file = host_standard_stream(fp)) {
        // Host stdout/stderr: the Vitreo console is UTF-8.
        stdio_host_call([&] { return ::fwrite(narrow.data(), 1, narrow.size(), host_file); });
        stdio_host_call([&] { return ::fflush(host_file); });
        return result;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) return -1;
    VfsFile& vf = it->second;
    auto write_bytes = [&](std::span<const u8> bytes, bool translate_lf) {
        if (bytes.empty()) return true;
        if (translate_lf && vf.text_mode) {
            return vfs_write_translated(vf, bytes) == bytes.size();
        }
        auto written = stream_write(vfs, vf, bytes);
        return written.is_ok() && written.value() == bytes.size();
    };
    if (!wide) {
        const bool ok = write_bytes(
            std::span<const u8>(reinterpret_cast<const u8*>(narrow.data()),
                                narrow.size()),
            true);
        return ok ? result : -1;
    }
    using Enc = VfsFile::Encoding;
    const Enc enc = vf.encoding == Enc::None ? Enc::Acp : vf.encoding;
    if (enc == Enc::Utf16Le) {
        std::vector<u8> bytes;
        bytes.reserve(units.size() * 2 + 8);
        for (u16 ch : units) {
            if (vf.text_mode && ch == u16{'\n'}) {
                bytes.insert(bytes.end(), {0x0D, 0x00, 0x0A, 0x00});
            } else {
                bytes.push_back(static_cast<u8>(ch & 0xFF));
                bytes.push_back(static_cast<u8>(ch >> 8));
            }
        }
        return write_bytes(bytes, false) ? result : -1;
    }
    if (enc == Enc::Utf8) {
        const bool ok = write_bytes(
            std::span<const u8>(reinterpret_cast<const u8*>(narrow.data()),
                                narrow.size()),
            true);
        return ok ? result : -1;
    }
    // ACP: one character at a time, WC_NO_BEST_FIT, so an unmappable
    // unit fails (EILSEQ in the UCRT) instead of becoming '?'. msvcrt.dll
    // instead drops the character, keeps going and still counts it, with
    // errno EILSEQ (measured: L"x\x263ay\n" writes "xy\r\n", returns 4).
    const bool skip_unmappable = flavor == crt_printf::Flavor::Msvcrt;
    bool dropped = false;
    constexpr u32 kNoBestFit = 0x400;
    std::vector<u8> bytes;
    bytes.reserve(units.size() * 2 + 8);
    bool failed = false;
    for (usize i = 0; i < units.size();) {
        usize n = 1;
        if (units[i] >= 0xD800 && units[i] <= 0xDBFF && i + 1 < units.size() &&
            units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
            n = 2;
        }
        u8 mb[8];
        const auto conv = codepage::wide_to_multi_byte(
            codepage::kCpAcp, kNoBestFit, &units[i], n, mb, sizeof(mb),
            nullptr, true);
        if (!conv.ok() || conv.count == 0 || conv.used_default) {
            if (skip_unmappable) {
                dropped = true;
                i += n;
                continue;
            }
            failed = true;
            break;
        }
        bytes.insert(bytes.end(), mb, mb + conv.count);
        i += n;
    }
    if (dropped) memory_manager.set_errno(42u);  // EILSEQ
    if (!write_bytes(bytes, true)) return -1;
    return failed ? -1 : result;
}

// Format then write. @p stream is the guest FILE*.
// (was the registrar's stream_printf lambda; its capture comes from @p c.)
int stream_printf(StdioContext& c, Marshaler& m, crt_printf::Flavor flavor,
                  crt_printf::Processor processor, u64 options, bool wide, u64 stream,
                  GuestAddr format, crt_printf::ArgCursor args) {
    CrtMemoryManager& memory_manager = c.memory_manager;
    if (stream == 0 || format == 0) {
        crt_printf::report_invalid(memory_manager, flavor, crt_printf::kEINVAL);
        return -1;
    }
    crt_printf::Target target;
    const crt_printf::Request request = crt_printf::make_request(
        memory_manager, flavor, processor, options, wide);
    const int result = crt_printf::format(m, request, format, args, target);
    const int written = write_formatted(c, stream,
                                        target.stored, wide, result, flavor);
    return result < 0 ? -1 : written;
}

// UCRT: int __stdio_common_vf[w]printf[_s|_p](unsigned __int64 options,
//           FILE* stream, const TCHAR* format, _locale_t, va_list)
// `options` takes two argument slots on x86.
template <crt_printf::Processor Processor, bool Wide>
void crt_stdio_common_vfprintf(Marshaler& m, StdioContext& c) {
    const auto processor = Processor;
    constexpr bool wide = Wide;
    const bool x64 = m.cpu_is_64bit();
    const usize b = x64 ? 1 : 2;
    const u64 options =
        x64 ? m.arg(0)
            : ((m.arg(0) & 0xFFFFFFFFULL) | (m.arg(1) << 32));
    m.set_return(static_cast<u32>(stream_printf(
        c, m, crt_printf::Flavor::Ucrt, processor, options, wide,
        m.arg_ptr(b), m.arg_ptr(b + 1),
        crt_printf::ArgCursor::va_list_at(m.arg_ptr(b + 3)))));
}

// msvcrt.dll: fprintf/vfprintf/printf/vprintf and the wide, _s and _p
// forms (Learn fprintf, fprintf_s, _fprintf_p families; all exported by
// the system msvcrt.dll on x86 and x64). printf writes to stdout, the
// FILE msvcrt publishes at _iob[1].
//
// One export of that family (was a loop over a kLegacy table).
struct Legacy {
    const char* name;
    bool wide;
    bool to_stdout;
    bool va;
    crt_printf::Processor processor;
};

template <bool Wide, bool ToStdout, bool Va, crt_printf::Processor Processor>
void crt_legacy_fprintf(Marshaler& m, StdioContext& c) {
    CrtDataBlock& crt_data = c.crt_data;
    constexpr Legacy entry{nullptr, Wide, ToStdout, Va, Processor};
    const usize fmt_index = entry.to_stdout ? 0 : 1;
    const u64 stream = entry.to_stdout
        ? crt_data.legacy_stream_addr(1, m.cpu_is_64bit())
        : m.arg(0);
    const crt_printf::ArgCursor args = entry.va
        ? crt_printf::ArgCursor::va_list_at(m.arg_ptr(fmt_index + 1))
        : crt_printf::ArgCursor::call_args(fmt_index + 1);
    m.set_return(static_cast<u32>(stream_printf(
        c, m, crt_printf::Flavor::Msvcrt, entry.processor, 0,
        entry.wide, stream, m.arg_ptr(fmt_index), args)));
}

using P = crt_printf::Processor;

// In registration order (thunk addresses follow it): the old loop over the
// UCRT variants, narrow then wide for each.
constexpr ExportRow<StdioContext> kStdioCommonFprintfExports[] = {
    row<StdioContext, crt_stdio_common_vfprintf<P::Standard, false>>("__stdio_common_vfprintf", 0, 0),
    row<StdioContext, crt_stdio_common_vfprintf<P::Standard, true>>("__stdio_common_vfwprintf", 0, 0),
    row<StdioContext, crt_stdio_common_vfprintf<P::Validating, false>>("__stdio_common_vfprintf_s", 0, 0),
    row<StdioContext, crt_stdio_common_vfprintf<P::Validating, true>>("__stdio_common_vfwprintf_s", 0, 0),
    row<StdioContext, crt_stdio_common_vfprintf<P::Positional, false>>("__stdio_common_vfprintf_p", 0, 0),
    row<StdioContext, crt_stdio_common_vfprintf<P::Positional, true>>("__stdio_common_vfwprintf_p", 0, 0),
};

// In registration order: the old loop over the kLegacy table.
constexpr ExportRow<StdioContext> kLegacyFprintfExports[] = {
    row<StdioContext, crt_legacy_fprintf<false, false, false, P::Standard>>("fprintf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, false, true, P::Standard>>("vfprintf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, true, false, P::Standard>>("printf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, true, true, P::Standard>>("vprintf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, false, false, P::Validating>>("fprintf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, false, true, P::Validating>>("vfprintf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, true, false, P::Validating>>("printf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, true, true, P::Validating>>("vprintf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, false, false, P::Positional>>("_fprintf_p", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, false, true, P::Positional>>("_vfprintf_p", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, true, false, P::Positional>>("_printf_p", 0, 0),
    row<StdioContext, crt_legacy_fprintf<false, true, true, P::Positional>>("_vprintf_p", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, false, false, P::Standard>>("fwprintf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, false, true, P::Standard>>("vfwprintf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, true, false, P::Standard>>("wprintf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, true, true, P::Standard>>("vwprintf", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, false, false, P::Validating>>("fwprintf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, false, true, P::Validating>>("vfwprintf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, true, false, P::Validating>>("wprintf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, true, true, P::Validating>>("vwprintf_s", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, false, false, P::Positional>>("_fwprintf_p", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, false, true, P::Positional>>("_vfwprintf_p", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, true, false, P::Positional>>("_wprintf_p", 0, 0),
    row<StdioContext, crt_legacy_fprintf<true, true, true, P::Positional>>("_vwprintf_p", 0, 0),
};

} // namespace

/// The fprintf family: UCRT __stdio_common_vf*printf* and msvcrt.dll's
/// fprintf/printf/wprintf exports.
void add_crt_stdio_fprintf_exports(DllExports& exports, const StdioContext& ctx) {
    // Owned by every entry (append_rows' shared_ptr overload).
    const auto shared = std::make_shared<StdioContext>(ctx);
    append_rows(exports, kStdioCommonFprintfExports, shared);
    append_rows(exports, kLegacyFprintfExports, shared);
}

} // namespace vitreo::winapi::crt_stdio_internal

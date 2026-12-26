// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_stream_io_registration.cpp
/// @brief Stream transfer exports: fread, fwrite, fgetc, fputc, fgets, fputs, ...

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/system/ntdll/io/file.hpp"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <span>
#include <vector>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

void crt_fread(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtMemoryManager& memory_manager = c.memory_manager;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    auto vfs_read_translated = [&vfs](VfsFile& vf, std::span<u8> dst) -> usize {
        return stdio_vfs_read_translated(vfs, vf, dst);
    };
    (void)mgr;
    GuestAddr buf_ptr = m.arg_ptr(0);
    usize size  = static_cast<usize>(m.arg(1));
    usize count = static_cast<usize>(m.arg(2));
    GuestAddr   fp    = m.arg_ptr(3);
    if (size == 0 || count == 0) { m.set_return(0); return; }
    if (buf_ptr == 0 || fp == 0) {
        if (!stdio_host_call([&] { return memory_manager.invalid_parameter(); })) return;
        memory_manager.set_errno(EINVAL);
        m.set_return(0);
        return;
    }
    if (FILE* host_file = host_standard_stream(fp)) {
        const usize total = size * count;
        std::vector<u8> tmp(total);
        const usize got = stdio_host_call([&] { return ::fread(tmp.data(), size, count, host_file); });
        const usize bytes = got * size;
        for (usize i = 0; i < bytes; ++i) {
            (void)m.write_u8(
                buf_ptr + static_cast<GuestAddr>(i), tmp[i]);
        }
        m.set_return(got);
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) {
        VITREO_TRACE("[crt] fread(fp=0x%llx) -> 0 (unknown stream)\n", fp);
        m.set_return(0);
        return;
    }
    usize total = size * count;
    std::vector<u8> tmp(total);
    usize got = vfs_read_translated(it->second, std::span<u8>(tmp));
    if (got > 0) {
        for (usize i = 0; i < got; ++i)
            (void)m.write_u8(buf_ptr + static_cast<GuestAddr>(i), tmp[i]);
    }
    VITREO_TRACE("[crt] fread(fp=0x%llx size=%zu count=%zu) -> %zu bytes\n",
                 fp, size, count, got);
    m.set_return(static_cast<u64>(size > 0 ? got / size : 0));
}

void crt_fwrite(Marshaler& m, StdioContext& c) {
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
    (void)mgr;
    GuestAddr buf_ptr = m.arg_ptr(0);
    usize size  = static_cast<usize>(m.arg(1));
    usize count = static_cast<usize>(m.arg(2));
    GuestAddr   fp    = m.arg_ptr(3);
    if (buf_ptr == 0 || size == 0 || count == 0) { m.set_return(0); return; }
    usize total = size * count;
    std::vector<u8> tmp(total);
    for (usize i = 0; i < total; ++i) {
        auto r = m.read_u8(buf_ptr + static_cast<GuestAddr>(i));
        tmp[i] = r.is_ok() ? r.value() : 0;
    }
    if (FILE* host_file = host_standard_stream(fp)) {
        const usize written =
            stdio_host_call([&] { return ::fwrite(tmp.data(), size, count, host_file); });
        m.set_return(written);
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) { m.set_return(0); return; }
    if (it->second.host_std_fd >= 0) {
        FILE* hf = std_host_file(mgr, it->second.host_std_fd);
        m.set_return(stdio_host_call([&] { return ::fwrite(tmp.data(), size, count, hf); }));
        return;
    }
    stdio_diag_vfs(m, "fwrite", fp, it->second);
    if (!capsule::has_access(it->second.access,
                             capsule::AccessMode::Write)) {
        set_stream_error(it->second, true);
        memory_manager.set_errno(9);  // EBADF
        m.set_return(0);
        return;
    }
    const usize written = vfs_write_translated(
        it->second, std::span<const u8>(tmp));
    m.set_return(static_cast<u64>(size > 0 ? written / size : 0));
}

void crt_fgetc(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    GuestAddr fp = m.arg_ptr(0);
    auto it = stdio_arena().files.find(fp);
    if (it != stdio_arena().files.end() &&
        !capsule::has_access(it->second.access,
                             capsule::AccessMode::Read)) {
        set_stream_error(it->second, true);
        m.set_return(static_cast<u32>(-1));  // EOF
        return;
    }
    m.set_return(static_cast<u32>(mgr.guest_fgetc(fp)));
}

void crt_putchar(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    const int ch = static_cast<int>(m.arg(0) & 0xFFu);
    stdio_host_call([&] { return std::fputc(ch, std_host_file(mgr, 1)); });
    m.set_return(static_cast<u32>(ch));   // returns the char, not 0/1
}

void crt_fputc(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    auto vfs_write_translated = [&vfs](VfsFile& vf, std::span<const u8> src) -> usize {
        return stdio_vfs_write_translated(vfs, vf, src);
    };
    (void)mgr;
    u8  ch = static_cast<u8>(m.arg(0));
    GuestAddr fp = m.arg_ptr(1);
    if (FILE* host_file = host_standard_stream(fp)) {
        m.set_return(static_cast<u32>(stdio_host_call([&] { return ::fputc(ch, host_file); })));
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) {
        m.set_return(static_cast<u64>(static_cast<i64>(-1)));
        return;
    }
    if (it->second.host_std_fd >= 0) {
        FILE* hf = std_host_file(mgr, it->second.host_std_fd);
        m.set_return(static_cast<u32>(stdio_host_call([&] { return ::fputc(ch, hf); })));
        return;
    }
    // Text mode: LF → CR-LF (same path as fwrite).
    const usize n = vfs_write_translated(
        it->second, std::span<const u8>(&ch, 1));
    if (n == 0) {
        m.set_return(static_cast<u64>(static_cast<i64>(-1)));
    } else {
        m.set_return(static_cast<u64>(ch));
    }
}

void crt_fgets(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtMemoryManager& memory_manager = c.memory_manager;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    (void)mgr;
    GuestAddr buf_ptr = m.arg_ptr(0);
    i32 n  = static_cast<i32>(m.arg(1));
    GuestAddr fp = m.arg_ptr(2);
    if (buf_ptr == 0 || fp == 0 || n <= 0) {
        if (!stdio_host_call([&] { return memory_manager.invalid_parameter(); })) return;
        memory_manager.set_errno(EINVAL);
        m.set_return(0);
        return;
    }
    if (FILE* host_file = host_standard_stream(fp)) {
        std::vector<char> tmp(static_cast<usize>(n));
        if (stdio_host_call([&] { return ::fgets(tmp.data(), n, host_file); }) == nullptr) {
            m.set_return(0);
            return;
        }
        for (i32 i = 0; i < n; ++i) {
            (void)m.write_u8(buf_ptr + static_cast<GuestAddr>(i),
                             static_cast<u8>(tmp[static_cast<usize>(i)]));
            if (tmp[static_cast<usize>(i)] == 0) break;
        }
        m.set_return(static_cast<u64>(buf_ptr));
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end()) { m.set_return(0); return; }
    if (!capsule::has_access(it->second.access,
                             capsule::AccessMode::Read)) {
        set_stream_error(it->second, true);
        m.set_return(0);
        return;
    }
    // Read up to n-1 bytes, stopping after a newline, then terminate.
    std::vector<u8> line(static_cast<usize>(n));
    const usize got = stdio_vfs_read_line(vfs, it->second,
                                          std::span<u8>(line.data(), static_cast<usize>(n - 1)));
    if (got == 0) { m.set_return(0); return; }
    line[got] = 0;
    (void)m.memory().write_bytes(buf_ptr, line.data(), got + 1);
    m.set_return(static_cast<u64>(buf_ptr));
}

// puts() writes the string to stdout AND appends a newline (fputs does
// not), returning a non-negative value on success. It was missing, so a
// guest calling it got 0xFFFFFFFF -- which reads as EOF, i.e. "the write
// failed" -- and no output at all.
void crt_puts(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    auto sr = m.read_ansi_string(m.arg_ptr(0));
    if (sr.is_err()) {
        m.set_return(static_cast<u32>(-1));  // EOF
        return;
    }
    FILE* out = std_host_file(mgr, 1);
    const int rc = stdio_host_call([&] { return ::fputs(sr.value().c_str(), out); });
    if (rc < 0 || stdio_host_call([&] { return ::fputc('\n', out); }) < 0) {
        m.set_return(static_cast<u32>(-1));
        return;
    }
    m.set_return(0);  // any non-negative value
}

void crt_fputs(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    capsule::Vfs& vfs = c.vfs;
    CrtDataBlock& crt_data = c.crt_data;
    const auto host_standard_stream = [&mgr, &crt_data](GuestAddr stream) -> FILE* {
        return stdio_host_standard_stream(mgr, crt_data, stream);
    };
    auto vfs_write_translated = [&vfs](VfsFile& vf, std::span<const u8> src) -> usize {
        return stdio_vfs_write_translated(vfs, vf, src);
    };
    (void)mgr;
    GuestAddr str_ptr = m.arg_ptr(0);
    GuestAddr fp = m.arg_ptr(1);
    if (FILE* host_file = host_standard_stream(fp)) {
        auto sr = m.read_ansi_string(str_ptr);
        if (sr.is_err()) {
            m.set_return(static_cast<u32>(-1));
            return;
        }
        m.set_return(static_cast<u32>(
            stdio_host_call([&] { return ::fputs(sr.value().c_str(), host_file); })));
        return;
    }
    auto it = stdio_arena().files.find(fp);
    if (it == stdio_arena().files.end() || str_ptr == 0) {
        m.set_return(static_cast<u64>(static_cast<i64>(-1)));
        return;
    }
    auto sr = m.read_ansi_string(str_ptr);
    if (sr.is_err()) {
        m.set_return(static_cast<u64>(static_cast<i64>(-1)));
        return;
    }
    const auto& s = sr.value();
    const usize n = vfs_write_translated(
        it->second,
        std::span<const u8>(
            reinterpret_cast<const u8*>(s.data()), s.size()));
    // Learn fputs: nonnegative on success, EOF on error.
    m.set_return(n == s.size()
                     ? static_cast<u64>(n)
                     : static_cast<u64>(static_cast<i64>(-1)));
}

void crt_ungetc(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    const i32 ch = static_cast<i32>(m.arg(0));
    const GuestAddr fp = m.arg_ptr(1);
    m.set_return(static_cast<u32>(mgr.guest_ungetc(ch, fp)));
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioTransferExportsA[] = {
    row<StdioContext, crt_fread>("fread", 4, 0),
    row<StdioContext, crt_fwrite>("fwrite", 5, 0),
    row<StdioContext, crt_fgetc>("fgetc", 6, 0),
};

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kStdioTransferExportsB[] = {
    row<StdioContext, crt_putchar>("putchar", 0, 0),
    row<StdioContext, crt_fputc>("fputc", 7, 0),
    row<StdioContext, crt_fgets>("fgets", 8, 0),
    row<StdioContext, crt_puts>("puts", 0, 0),
    row<StdioContext, crt_fputs>("fputs", 9, 0),
    row<StdioContext, crt_ungetc>("ungetc", 10, 0),
};

} // namespace

/// fread, fwrite, fgetc, putchar, fputc, fgets, puts, fputs and ungetc.
void add_crt_stdio_transfer_exports(DllExports& exports, const StdioContext& ctx) {
    // Owned by every entry (append_rows' shared_ptr overload).
    const auto shared = std::make_shared<StdioContext>(ctx);
    append_rows(exports, kStdioTransferExportsA, shared);
    // int getc(FILE*) -- Learn: identical to fgetc, implemented as a function
    // export in msvcrt.dll as well as the macro; same stream lock binding
    // (crt_stdio_export_locking.cpp lists it with fgetc).
    {
        ExportEntry getc_entry = exports.entries.back();
        getc_entry.name = "getc";
        getc_entry.ordinal = 0;
        exports.entries.push_back(std::move(getc_entry));
    }
    append_rows(exports, kStdioTransferExportsB, shared);
}

} // namespace vitreo::winapi::crt_stdio_internal

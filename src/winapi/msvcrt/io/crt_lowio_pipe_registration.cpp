// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_lowio_pipe_registration.cpp
/// @brief _pipe, _commit, _getmaxstdio and _setmaxstdio.
///
/// Sources: the Learn pages of each function, the UCRT source the Windows
/// SDK ships (conio/pipe.cpp, lowio/commit.cpp, stdio/setmaxf.cpp) for the
/// UCRT, and tools/oracle_probe/msvcrt_staples_probe.c for msvcrt.dll
/// (tests/oracle_data/msvcrt_staples_probe{32,64}.expected, x86 = x64).

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/export_table.hpp"
#include "capsule/vfs/vfs.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "core/memory/guest_memory.hpp"

#include <cstdio>
#include <memory>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

constexpr u32 ENOMEM_LOWIO = 12;
constexpr u32 kGenericRead = 0x80000000u;
constexpr u32 kGenericWrite = 0x40000000u;
constexpr u32 kFileWriteData = 0x0002u;
constexpr u32 kFileAppendData = 0x0004u;

void set_errno(CrtMemoryManager& memory_manager, u32 value) {
    memory_manager.set_errno(value);
}

// int _pipe(int* pfds, unsigned int psize, int textmode)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/pipe
//  * pfds NULL, or textmode with a bit other than _O_NOINHERIT/_O_BINARY/
//    _O_TEXT or with both _O_BINARY and _O_TEXT: -1, errno EINVAL, _doserrno
//    0 (then the invalid-parameter handler); pfds[0] = pfds[1] = -1 first;
//  * otherwise CreatePipe with an inheritable pair unless _O_NOINHERIT
//    (pipe_inherit rows), pfds[0] the read and pfds[1] the write descriptor
//    (the two lowest free ones: 3 and 4), msvcrt leaving errno 0; binary when _O_BINARY, or when
//    neither mode bit is set and _fmode is _O_BINARY, else ANSI text (a text
//    write of "a\nb" puts "a\r\nb" on the pipe, pipe_raw rows); psize 0 is
//    accepted;
//  * no free descriptor: EMFILE, _doserrno 0, both handles closed.
void crt_pipe(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    CrtMemoryManager& memory_manager = c.memory_manager;
    const GuestAddr pfds = m.arg_ptr(0);
    const i32 textmode = static_cast<i32>(m.arg32(2));
    const auto invalid = [&] {
        memory_manager.set_doserrno(0);
        set_errno(memory_manager, EINVAL_LOWIO);
        if (!memory_manager.invalid_parameter()) return;
        m.set_return(0xFFFFFFFFu);
    };
    if (pfds == 0) return invalid();
    if (m.write_u32(pfds, 0xFFFFFFFFu).is_err() ||
        m.write_u32(pfds + 4, 0xFFFFFFFFu).is_err()) {
        (void)m.raise_access_violation(true, pfds);
        return;
    }
    if ((textmode & ~(O_NOINHERIT_VALUE | O_BINARY_VALUE | O_TEXT_VALUE)) != 0 ||
        (textmode & (O_BINARY_VALUE | O_TEXT_VALUE)) == (O_BINARY_VALUE | O_TEXT_VALUE)) {
        return invalid();
    }
    const bool inheritable = (textmode & O_NOINHERIT_VALUE) == 0;
    FileManager* files = mgr.file_manager();
    Handle read_handle = NULL_HANDLE;
    Handle write_handle = NULL_HANDLE;
    if (files == nullptr ||
        !files->create_anonymous_pipe(read_handle, write_handle, inheritable)) {
        // CreatePipe's ERROR_NOT_ENOUGH_MEMORY maps to ENOMEM.
        memory_manager.set_doserrno(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        set_errno(memory_manager, ENOMEM_LOWIO);
        m.set_return(0xFFFFFFFFu);
        return;
    }
    const u32 fmode = m.memory().read_u32(c.crt_data.fmode_addr()).value_or(0);
    const bool binary = (textmode & O_BINARY_VALUE) != 0 ||
        ((textmode & O_TEXT_VALUE) == 0 && fmode == static_cast<u32>(O_BINARY_VALUE));
    const auto make_entry = [&](Handle handle, u32 access) {
        LowIoFd entry;
        entry.handle = capsule::INVALID_FILE_HANDLE;
        entry.os_handle = handle;
        entry.kernel_io = true;
        entry.owns_handle = true;
        entry.text_mode = !binary;
        entry.translation_mode = binary ? O_BINARY_VALUE : O_TEXT_VALUE;
        entry.noinherit = !inheritable;
        entry.win32_access = access;
        return entry;
    };
    const auto out_of_descriptors = [&](i32 allocated) {
        if (allocated >= 0) stdio_arena().descriptors.erase(allocated);
        set_errno(memory_manager, EMFILE_LOWIO);
        memory_manager.set_doserrno(0);
        (void)files->close_file(read_handle);
        (void)files->close_file(write_handle);
        m.set_return(0xFFFFFFFFu);
    };
    const i32 read_fd = stdio_alloc_fd(mgr);
    if (read_fd < 0) return out_of_descriptors(-1);
    stdio_arena().descriptors[read_fd] = make_entry(read_handle, kGenericRead);
    const i32 write_fd = stdio_alloc_fd(mgr);
    if (write_fd < 0) return out_of_descriptors(read_fd);
    stdio_arena().descriptors[write_fd] = make_entry(write_handle, kGenericWrite);
    stdio_bind_reused_standard(mgr, read_fd);
    stdio_bind_reused_standard(mgr, write_fd);
    (void)m.write_u32(pfds, static_cast<u32>(read_fd));
    (void)m.write_u32(pfds + 4, static_cast<u32>(write_fd));
    // msvcrt.dll leaves errno 0 after a successful _pipe (pipe rows: a 1234
    // seed reads 0); the UCRT source does not touch it.
    if (CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt) set_errno(memory_manager, 0);
    m.set_return(0);
}

/// FlushFileBuffers on a kernel HANDLE, as Vitreo's kernel32 performs it
/// (kernel32 file_handle_ops.cpp): a disk file flushes its VFS file; a pipe
/// or device has no drain fence to wait on and fails loudly. Returns 0 or the
/// Win32 error.
u32 flush_kernel_handle(StdioContext& c, Handle handle) {
    FileManager* files = c.mgr.file_manager();
    if (files == nullptr) return error_codes::ERROR_INVALID_HANDLE;
    HandleTable& table = files->handle_table();
    const HandleType type = table.get_type(handle);
    switch (type) {
        case HandleType::File: case HandleType::Pipe: case HandleType::Mailslot:
        case HandleType::Device: case HandleType::HidDevice: break;
        default: return error_codes::ERROR_INVALID_HANDLE;
    }
    if ((table.get_access(handle) & (kGenericWrite | kFileWriteData | kFileAppendData)) == 0) {
        return error_codes::ERROR_ACCESS_DENIED;
    }
    const capsule::FileHandle file =
        type == HandleType::File ? files->vfs_handle_for(handle) : capsule::INVALID_FILE_HANDLE;
    if (file == capsule::INVALID_FILE_HANDLE) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            std::fprintf(stderr, "[vitreo] UNIMPLEMENTED msvcrt!_commit: FlushFileBuffers "
                                 "on a pipe or device descriptor (no drain fence)\n");
        }
        return error_codes::ERROR_CALL_NOT_IMPLEMENTED;
    }
    return c.vfs.flush(file).is_ok() ? 0u : error_codes::ERROR_INVALID_HANDLE;
}

// int _commit(int fd)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/commit
// FlushFileBuffers on the descriptor's handle: 0 on success; otherwise -1,
// errno EBADF and _doserrno = GetLastError(). A descriptor that is not open
// (msvcrt_staples_probe commit rows: -1, 3 before any open, 9999, 2048,
// INT_MAX, a closed one): -1, EBADF, the invalid-parameter handler (the UCRT
// skips the handler for -2).
void crt_commit(Marshaler& m, StdioContext& c) {
    CrtStdioManager& mgr = c.mgr;
    CrtMemoryManager& memory_manager = c.memory_manager;
    const auto fd = static_cast<i32>(m.arg(0));
    const auto fail = [&](u32 doserrno) {
        memory_manager.set_doserrno(doserrno);
        set_errno(memory_manager, EBADF_VALUE);
        m.set_return(0xFFFFFFFFu);
    };
    const auto not_open = [&] {
        set_errno(memory_manager, EBADF_VALUE);
        if (fd != -2 && !memory_manager.invalid_parameter()) return;
        m.set_return(0xFFFFFFFFu);
    };
    u32 error = 0;
    if (fd >= 0 && fd <= 2 && !stdio_arena().descriptors.contains(fd)) {
        const StdDescriptor& desc = std_descriptor(mgr, fd);
        if (desc.kind == StdKind::Closed) return not_open();
        // No standard handle: FlushFileBuffers((HANDLE)-2).
        error = desc.kind == StdKind::None || desc.handle == 0
            ? error_codes::ERROR_INVALID_HANDLE
            : flush_kernel_handle(c, desc.handle);
    } else {
        auto it = stdio_arena().descriptors.find(fd);
        if (it == stdio_arena().descriptors.end()) return not_open();
        LowIoFd& entry = it->second;
        if (entry.kernel_io) {
            error = flush_kernel_handle(c, entry.os_handle);
        } else if ((entry.win32_access & kGenericWrite) == 0) {
            error = error_codes::ERROR_ACCESS_DENIED;
        } else {
            error = c.vfs.flush(entry.handle).is_ok() ? 0u : error_codes::ERROR_INVALID_HANDLE;
        }
    }
    if (error != 0) return fail(error);
    m.set_return(0);
}

/// _setmaxstdio's bounds: msvcrt.dll [20, 2048] (setmaxstdio rows), the
/// UCRT [_IOB_ENTRIES = 3, _NHANDLE_ = 8192] (stdio/setmaxf.cpp,
/// corecrt_internal_lowio.h).
struct StreamBounds { i32 minimum; i32 maximum; };
StreamBounds stream_bounds() {
    return CrtDllFlavorScope::current() == CrtDllFlavor::Msvcrt
        ? StreamBounds{20, 2048} : StreamBounds{3, 8192};
}

// int _getmaxstdio(void)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/getmaxstdio
// The stream limit, 512 until _setmaxstdio changes it.
void crt_getmaxstdio(Marshaler& m, StdioContext& c) {
    (void)c;
    m.set_return(static_cast<u32>(stdio_arena().max_streams));
}

// int _setmaxstdio(int new_max)
//
// Learn: https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/setmaxstdio
// A value outside the DLL's bounds: -1, errno EINVAL (then the invalid-
// parameter handler), limit unchanged. Otherwise the new limit is returned;
// lowering it below the streams in use fails with -1 and no errno (the CRT
// cannot free an in-use stream slot). fopen, _fdopen and tmpfile past the
// limit fail with EMFILE.
void crt_setmaxstdio(Marshaler& m, StdioContext& c) {
    const i32 requested = static_cast<i32>(m.arg32(0));
    const StreamBounds bounds = stream_bounds();
    if (requested < bounds.minimum || requested > bounds.maximum) {
        set_errno(c.memory_manager, EINVAL_LOWIO);
        if (!c.memory_manager.invalid_parameter()) return;
        m.set_return(0xFFFFFFFFu);
        return;
    }
    if (requested < stdio_open_stream_count()) {
        m.set_return(0xFFFFFFFFu);
        return;
    }
    stdio_arena().max_streams = requested;
    m.set_return(static_cast<u32>(requested));
}

// In registration order (thunk addresses follow it).
constexpr ExportRow<StdioContext> kLowioPipeExports[] = {
    row<StdioContext, crt_pipe>("_pipe", 0, 0),
    row<StdioContext, crt_commit>("_commit", 0, 0),
    row<StdioContext, crt_getmaxstdio>("_getmaxstdio", 0, 0),
    row<StdioContext, crt_setmaxstdio>("_setmaxstdio", 0, 0),
};

} // namespace

/// _pipe, _commit, _getmaxstdio and _setmaxstdio.
void add_crt_lowio_pipe_exports(DllExports& exports, const StdioContext& ctx) {
    append_rows(exports, kLowioPipeExports, std::make_shared<StdioContext>(ctx));
}

} // namespace vitreo::winapi::crt_stdio_internal

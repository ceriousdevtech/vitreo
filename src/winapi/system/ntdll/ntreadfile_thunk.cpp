// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntreadfile_thunk.cpp
/// @brief ntdll.dll NtReadFile export handler.
///
/// Reads the arguments from the guest, calls NtdllExtManager::nt_read_file
/// and writes the data and IO_STATUS_BLOCK.

#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/core/thunk_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/vm/file_mapping.hpp"
#include "winapi/system/ntdll/loader/module.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/system/ntdll/nls/string_conv.hpp"
#include "winapi/common/write_sha1_debug.hpp"
#include "capsule/vfs/filesystem.hpp"

#include <algorithm>
#include <cwctype>
#include <cstring>
#include <memory>
#include <span>
#include <vector>
#include <unistd.h>
#include <sys/time.h>

namespace vitreo::winapi::inline ntdll {

namespace {

/// NtReadFile / NtWriteFile on a handle that is not a VFS file -- an anonymous
/// or named pipe, a console handle, a mailslot -- is the same request ReadFile /
/// WriteFile make (they are that service on Windows), so it goes through the
/// same handle-type dispatch; the Win32 error becomes the NTSTATUS the
/// service reports (RtlNtStatusToDosError's pairs for these I/O statuses).
[[nodiscard]] u32 io_status_for_win32_error(u32 error) {
    switch (error) {
    case error_codes::ERROR_SUCCESS: return nt_status::STATUS_SUCCESS;
    case error_codes::ERROR_HANDLE_EOF: return 0xC0000011u;          // STATUS_END_OF_FILE
    case error_codes::ERROR_BROKEN_PIPE: return 0xC000014Bu;         // STATUS_PIPE_BROKEN
    case error_codes::ERROR_NO_DATA: return 0xC00000B1u;             // STATUS_PIPE_CLOSING
    case error_codes::ERROR_PIPE_NOT_CONNECTED: return 0xC00000B0u;  // STATUS_PIPE_DISCONNECTED
    case error_codes::ERROR_PIPE_LISTENING: return 0xC00000B3u;      // STATUS_PIPE_LISTENING
    case error_codes::ERROR_MORE_DATA: return 0x80000005u;           // STATUS_BUFFER_OVERFLOW
    case error_codes::ERROR_IO_PENDING: return 0x00000103u;          // STATUS_PENDING
    case error_codes::ERROR_ACCESS_DENIED: return nt_status::STATUS_ACCESS_DENIED;
    case error_codes::ERROR_INVALID_HANDLE: return nt_status::STATUS_INVALID_HANDLE;
    case error_codes::ERROR_NOACCESS: return nt_status::STATUS_ACCESS_VIOLATION;
    default: return nt_status::STATUS_INVALID_PARAMETER;
    }
}

[[nodiscard]] bool is_win32_stream_handle(NtdllExtManager& mgr, Handle handle) {
    if (mgr.vfs_handle_for(handle).has_value() || mgr.file_manager() == nullptr) return false;
    switch (mgr.file_manager()->handle_table().get_type(handle)) {
    case HandleType::Pipe:
    case HandleType::Mailslot:
    case HandleType::ConsoleInput:
    case HandleType::ConsoleOutput:
    case HandleType::File:
        return true;
    default:
        return false;
    }
}

}  // namespace

// =============================================================================
// NtReadFile Thunk
// =============================================================================

void ntdll::impl_NtReadFile(Marshaler& m, NtdllExtManager& mgr) {
    // NTSTATUS NtReadFile(
    //   HANDLE           FileHandle,         // arg 0
    //   HANDLE           Event,              // arg 1 - ignored
    //   PIO_APC_ROUTINE  ApcRoutine,         // arg 2 - ignored
    //   PVOID            ApcContext,         // arg 3 - ignored
    //   PIO_STATUS_BLOCK IoStatusBlock,      // arg 4 - out
    //   PVOID            Buffer,             // arg 5
    //   ULONG            Length,             // arg 6
    //   PLARGE_INTEGER   ByteOffset,         // arg 7 - optional
    //   PULONG           Key                 // arg 8 - ignored
    // );

    const Handle file_handle        = static_cast<Handle>(m.arg(0));
    const Handle event              = static_cast<Handle>(m.arg(1));
    const GuestAddr apc_routine     = m.arg_ptr(2);
    const GuestAddr apc_context     = m.arg_ptr(3);
    const GuestAddr io_status_ptr   = m.arg_ptr(4);
    const GuestAddr buffer_addr     = m.arg_ptr(5);
    const u32 length                = static_cast<u32>(m.arg(6));
    const GuestAddr byte_offset_ptr = m.arg_ptr(7);
    // arg 8 (Key) ignored

    // Read byte offset if provided
    i64 byte_offset = -1;  // -1 = use current position
    if (byte_offset_ptr != 0) {
        auto lo_res = m.read_u32(byte_offset_ptr);
        auto hi_res = m.read_u32(byte_offset_ptr + 4);
        if (lo_res.is_ok() && hi_res.is_ok()) {
            byte_offset = static_cast<i64>(
                static_cast<u64>(lo_res.value()) |
                (static_cast<u64>(hi_res.value()) << 32)
            );
            // Special value 0xFFFFFFFFFFFFFFFF means use current position
            if (byte_offset == -1LL) {
                byte_offset = -1;
            }
        }
    }

    if (is_win32_stream_handle(mgr, file_handle)) {
        u32 got = 0;
        // The service leaves the thread's last error alone.
        const u32 saved_error = winapi::get_last_error();
        winapi::set_last_error(error_codes::ERROR_SUCCESS);
        const bool ok = mgr.file_manager()->read_file(file_handle, buffer_addr, length, 0, &got);
        u32 status = ok ? nt_status::STATUS_SUCCESS
                        : io_status_for_win32_error(winapi::get_last_error());
        winapi::set_last_error(saved_error);
        if (status == nt_status::STATUS_ACCESS_VIOLATION) {
            // The buffer is checked before there is a request to complete:
            // status block and event stay as they are (read_split_buffer_probe).
            m.set_return(status);
            return;
        }
        // ReadFile reports end of file as success with no bytes; the service
        // reports STATUS_END_OF_FILE for a file handle there.
        if (ok && got == 0 && length != 0 &&
            mgr.file_manager()->handle_table().get_type(file_handle) == HandleType::File) {
            status = 0xC0000011u;
        }
        if (io_status_ptr != 0) {
            (void)m.write_u32(io_status_ptr, status);
            (void)m.write_ptr(io_status_ptr + (m.cpu_is_64bit() ? 8 : 4), got);
        }
        if (status != 0x00000103u && event != 0 && mgr.sync_manager() != nullptr) {
            (void)mgr.sync_manager()->set_event(event);
        }
        if (status != 0x00000103u && apc_routine != 0 && mgr.thread_manager() != nullptr) {
            (void)mgr.thread_manager()->queue_nt_io_apc(apc_routine, apc_context, io_status_ptr);
        }
        VITREO_TRACE("[ntdll] NtReadFile(stream): handle=0x%x len=%u -> status=0x%x read=%u\n",
                     file_handle, length, status, got);
        m.set_return(status);
        return;
    }

    // Straight into the guest's buffer where all of it may be written in one
    // piece, through a buffer of our own otherwise.
    u32 bytes_read = 0;
    u32 status = nt_status::STATUS_SUCCESS;
    if (Byte* target = m.memory().host_ptr_store(buffer_addr, length)) {
        status = mgr.nt_read_file(file_handle,
                                  std::span<u8>(reinterpret_cast<u8*>(target), length),
                                  byte_offset, bytes_read);
    } else if (length != 0 &&
               !m.memory().is_range_writable(buffer_addr, length, m.cpu_is_64bit())) {
        // Handle, access, buffer, in this order; an empty read tells about the
        // first two. Status block and event stay as they are
        // (read_split_buffer_probe).
        status = mgr.nt_read_file(file_handle, std::span<u8>{}, -1, bytes_read);
        m.set_return(status == nt_status::STATUS_SUCCESS ? nt_status::STATUS_ACCESS_VIOLATION
                                                         : status);
        return;
    } else {
        // Not cleared: see FileManager::read_file_impl.
        const auto host_buf = std::make_unique_for_overwrite<u8[]>(length);
        status = mgr.nt_read_file(file_handle, std::span<u8>(host_buf.get(), length),
                                  byte_offset, bytes_read);
        if (status == nt_status::STATUS_SUCCESS && bytes_read > 0 &&
            m.memory().write_bytes(buffer_addr, reinterpret_cast<const Byte*>(host_buf.get()),
                                   bytes_read).is_err()) {
            status = nt_status::STATUS_ACCESS_VIOLATION;
            bytes_read = 0;
        }
    }

    // Write IO_STATUS_BLOCK
    if (io_status_ptr != 0) {
        (void)m.write_u32(io_status_ptr, status);
        (void)m.write_ptr(
            io_status_ptr + (m.cpu_is_64bit() ? 8 : 4), bytes_read);
    }

    // Learn NtReadFile: Event is signaled when the read completes. A caller
    // that WaitForSingleObject's that event (or SleepEx for ApcRoutine) must
    // observe completion -- ignoring these leaves the thread parked.
    if (event != 0 && mgr.sync_manager() != nullptr) {
        (void)mgr.sync_manager()->set_event(event);
    }
    if (apc_routine != 0 && mgr.thread_manager() != nullptr) {
        (void)mgr.thread_manager()->queue_nt_io_apc(
            apc_routine, apc_context, io_status_ptr);
    }

    VITREO_TRACE("[ntdll] NtReadFile: handle=0x%x len=%u offset=%lld -> status=0x%x read=%u\n",
                file_handle, length, static_cast<long long>(byte_offset), status, bytes_read);

    m.set_return(static_cast<u64>(status));
}

} // namespace vitreo::winapi::ntdll

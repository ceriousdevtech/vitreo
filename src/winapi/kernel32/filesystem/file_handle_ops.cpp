#include "winapi/system/ntdll/io/thread_io_pending.hpp"
#include <array>
#include <thread>
#include "winapi/kernel32/synchronization/io_event_contract.generated.hpp"
// SPDX-License-Identifier: LGPL-2.1-only

/// @file file_handle_ops.cpp
/// @brief FlushFileBuffers, SetEndOfFile, GetFileInformationByHandle and the DeviceIoControl entry.
///
/// Kernel32ExtManager's operations on an open file handle. DeviceIoControl
/// here is the export's entry point; the control codes are served by
/// device_io_control.cpp.

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_internal.hpp"
#include "winapi/system/ntdll/object/synthetic_handle_registry.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/thread/thread.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"
#include "core/sync/ntsync.hpp"
#include "ipc/ipc_gate.hpp"
#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/kernel32/filesystem/file_search.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"
#include "ipc/process_handle.hpp"

#include "winapi/kernel32/filesystem/flush_buffers.generated.inc"

#include <chrono>
#include <mutex>
#include <cstring>
#include <string>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

// =============================================================================
// File I/O
// =============================================================================

void Kernel32ExtManager::impl_FlushFileBuffers(Marshaler& m) {
    // Learn fileapi/FlushFileBuffers; flush_buffers_probe{32,64}.expected:
    // disk append access is sufficient; pipes require peer-consumption drain.
    const Handle h_file = static_cast<Handle>(m.arg(0));
    const auto fail = [&](u32 error) { set_last_error(error); m.set_return(0); };
    const auto unsupported = [&] {
        static std::once_flag once;
        std::call_once(once, [] { std::fprintf(stderr,
            "[vitreo] UNIMPLEMENTED kernel32!FlushFileBuffers: pipe drain or unbacked file/device flush\n"); });
        fail(error_codes::ERROR_CALL_NOT_IMPLEMENTED);
    };
    if (!m_file_manager) { fail(flush_buffers_sdk::ERROR_INVALID_HANDLE); return; }
    HandleTable& ht = m_file_manager->handle_table();
    const HandleType type = ht.get_type(h_file);
    switch (type) {
        case HandleType::File: case HandleType::Pipe: case HandleType::Mailslot:
        case HandleType::Device: case HandleType::HidDevice: break;
        default: fail(flush_buffers_sdk::ERROR_INVALID_HANDLE); return;
    }
    const u32 access = ht.get_access(h_file);
    if (!(access & (flush_buffers_sdk::GENERIC_WRITE |
                    flush_buffers_sdk::FILE_WRITE_DATA |
                    flush_buffers_sdk::FILE_APPEND_DATA))) {
        fail(flush_buffers_sdk::ERROR_ACCESS_DENIED);
        return;
    }
    // Unix socket queues do not expose the Windows peer-consumption fence.
    // An empty pipe is not a basis for claiming its drain contract succeeds.
    if (type != HandleType::File) { unsupported(); return; }
    capsule::FileHandle vfs_h = m_file_manager->vfs_handle_for(h_file);
    if (vfs_h == capsule::INVALID_FILE_HANDLE && m_ntdll_ext_manager) {
        if (const auto nt = m_ntdll_ext_manager->vfs_handle_for(h_file)) vfs_h = *nt;
    }
    if (vfs_h == capsule::INVALID_FILE_HANDLE) { unsupported(); return; }
    const auto result = m_vfs.flush(vfs_h);
    if (result.is_err()) { fail(vfs_error_to_win32(result.error())); return; }
    m.set_return(1);
}

void Kernel32ExtManager::impl_SetEndOfFile(Marshaler& m) {
    // BOOL SetEndOfFile(HANDLE hFile)
    const Handle handle = static_cast<Handle>(m.arg(0));

    if (m_file_manager && m_file_manager->vfs_handle_for(handle) != capsule::INVALID_FILE_HANDLE) {
        m.set_return(m_file_manager->set_end_of_file(handle) ? 1 : 0);
        return;
    }
    if (m_ntdll_ext_manager && m_ntdll_ext_manager->vfs_handle_for(handle).has_value()) {
        const u32 status = m_ntdll_ext_manager->nt_set_end_of_file(handle);
        m.set_return(status == 0 ? 1 : 0);
        return;
    }

    set_last_error(error_codes::ERROR_INVALID_HANDLE);
    m.set_return(0);
}

void Kernel32ExtManager::impl_GetFileInformationByHandle(Marshaler& m) {
    // BOOL GetFileInformationByHandle(HANDLE hFile,
    //   LPBY_HANDLE_FILE_INFORMATION lpFileInformation)
    const Handle h_file = static_cast<Handle>(m.arg(0));
    const GuestAddr info_ptr = m.arg_ptr(1);
    if (info_ptr == 0 || m_file_manager == nullptr) {
        set_last_error(error_codes::ERROR_INVALID_PARAMETER);
        m.set_return(0);
        return;
    }

    // Devices (std_handle_probe, x86 = x64): a console and the NUL device
    // fail ERROR_INVALID_FUNCTION; an anonymous pipe answers attributes
    // FILE_ATTRIBUTE_NORMAL, one link, every other field zero (vol_nz=0).
    switch (m_file_manager->info_device(h_file)) {
        case FileManager::InfoDevice::Console:
        case FileManager::InfoDevice::Nul:
            set_last_error(error_codes::ERROR_INVALID_FUNCTION);
            m.set_return(0);
            return;
        case FileManager::InfoDevice::Pipe: {
            std::array<u8, 52> zero{};
            if (m_memory.write_bytes(info_ptr, zero.data(), zero.size()).is_err()) {
                set_last_error(error_codes::ERROR_NOACCESS);
                m.set_return(0);
                return;
            }
            (void)m_memory.write_u32(info_ptr + 0, 0x80u);   // FILE_ATTRIBUTE_NORMAL
            (void)m_memory.write_u32(info_ptr + 40, 1u);     // nNumberOfLinks
            m.set_return(1);
            return;
        }
        case FileManager::InfoDevice::NotDevice:
            break;
    }

    const capsule::FileHandle vfs_handle = m_file_manager->vfs_handle_for(h_file);
    if (vfs_handle == capsule::INVALID_FILE_HANDLE) {
        set_last_error(error_codes::ERROR_INVALID_HANDLE);
        VITREO_TRACE("[file] GetFileInformationByHandle(0x%x) -> FALSE (unknown handle)\n",
                     h_file);
        m.set_return(0);
        return;
    }

    auto info_result = m_vfs.stat_handle(vfs_handle);
    if (info_result.is_err()) {
        set_last_error(vfs_error_to_win32(info_result.error()));
        VITREO_TRACE("[file] GetFileInformationByHandle(0x%x) -> FALSE (%s)\n",
                     h_file, capsule::vfs_error_to_string(info_result.error()));
        m.set_return(0);
        return;
    }

    const capsule::FileInfo& info = info_result.value();
    const u32 attrs = static_cast<u32>(info.attributes) == 0
        ? 0x80u : static_cast<u32>(info.attributes);
    const auto write_u64 = [&](GuestAddr address, u64 value) {
        (void)m_memory.write_u32(address, static_cast<u32>(value));
        (void)m_memory.write_u32(address + 4, static_cast<u32>(value >> 32));
    };

    (void)m_memory.write_u32(info_ptr + 0, attrs);
    write_u64(info_ptr + 4, info.creation_time);
    write_u64(info_ptr + 12, info.last_access_time);
    write_u64(info_ptr + 20, info.last_write_time);
    (void)m_memory.write_u32(info_ptr + 28, static_cast<u32>(info.volume_id));
    (void)m_memory.write_u32(info_ptr + 32, static_cast<u32>(info.size >> 32));
    (void)m_memory.write_u32(info_ptr + 36, static_cast<u32>(info.size));
    (void)m_memory.write_u32(info_ptr + 40, info.link_count);
    (void)m_memory.write_u32(info_ptr + 44, static_cast<u32>(info.file_id >> 32));
    (void)m_memory.write_u32(info_ptr + 48, static_cast<u32>(info.file_id));

    VITREO_TRACE("[file] GetFileInformationByHandle(0x%x) size=%llu attrs=0x%x id=%llx:%llx -> TRUE\n",
                 h_file, static_cast<unsigned long long>(info.size), attrs,
                 static_cast<unsigned long long>(info.volume_id),
                 static_cast<unsigned long long>(info.file_id));
    m.set_return(1);
}

void Kernel32ExtManager::impl_DeviceIoControl(Marshaler& m) {
    // BOOL DeviceIoControl(HANDLE hDevice, DWORD dwIoControlCode,
    //   LPVOID lpInBuffer, DWORD nInBufferSize,
    //   LPVOID lpOutBuffer, DWORD nOutBufferSize,
    //   LPDWORD lpBytesReturned, LPOVERLAPPED lpOverlapped)
    const Handle handle = static_cast<Handle>(m.arg(0));
    const u32 control_code = static_cast<u32>(m.arg(1));
    const GuestAddr input = m.arg_ptr(2);
    const u32 input_size = static_cast<u32>(m.arg(3));
    const GuestAddr output = m.arg_ptr(4);
    const u32 output_size = static_cast<u32>(m.arg(5));
    GuestAddr bytes_returned = m.arg_ptr(6);
    const GuestAddr overlapped=m.arg_ptr(7);
    if(overlapped && m_handle_table && m_handle_table->get_type(handle)==HandleType::HidDevice) {
        static std::once_flag once;
        std::call_once(once,[]{std::fprintf(stderr,"[vitreo] UNIMPLEMENTED kernel32!DeviceIoControl: overlapped HID control request\n");});
        set_last_error(error_codes::ERROR_NOT_SUPPORTED);m.set_return(0);return;
    }

    // An OVERLAPPED request on a handle opened with FILE_FLAG_OVERLAPPED is
    // asynchronous (Learn DeviceIoControl): a request that completes at
    // once returns TRUE and still signals hEvent / posts to the completion
    // port; one that has to wait returns FALSE with ERROR_IO_PENDING and
    // completes later through the same OVERLAPPED. Blocking the issuing
    // thread instead (FSCTL_READ_USN_JOURNAL waiting for a record) starved
    // every other wait that thread multiplexes -- a service waiting on both
    // the journal and its named pipes stopped answering pipe clients.
    if (overlapped != 0 && m_file_manager != nullptr && m_handle_table &&
        m_handle_table->get_type(handle) != HandleType::HidDevice &&
        m_file_manager->is_overlapped_file(handle)) {
        const bool is_64bit = m.cpu_is_64bit();
        const u32 preparation = m_file_manager->prepare_overlapped_io(handle, overlapped, is_64bit);
        if (preparation) { set_last_error(preparation); m.set_return(0); return; }
        u32 done = 0;
        bool would_block = false;
        const bool ok = m_file_manager->device_io_control_nowait(
            handle, control_code, input, input_size, output, output_size, done, would_block);
        if (!would_block) {
            if (!ok) {
                const u32 error = get_last_error();
                m_file_manager->abandon_overlapped_io(handle, overlapped, is_64bit, error);
                set_last_error(error);
                m.set_return(0);
                return;
            }
            if (bytes_returned != 0) (void)m_memory.write_u32(bytes_returned, done);
            complete_overlapped_file_io(handle, done, overlapped, is_64bit, 0, 0,
                                        /*completed_synchronously=*/true);
            m.set_return(1);
            return;
        }
        // The wait runs on a worker; the request completes when it ends
        // (a record arrived, or the handle closed: ERROR_OPERATION_ABORTED).
        // GetThreadIOPendingFlag: the issuer has I/O pending until the
        // worker has published the completion.
        std::thread([this, handle, control_code, input, input_size, output, output_size,
                     overlapped, is_64bit, pending_mark = io_pending_for_current_thread()] {
            u32 count = 0;
            const bool done_ok = m_file_manager->device_io_control(
                handle, control_code, input, input_size, output, output_size, count);
            const u32 error = done_ok ? 0u : get_last_error();
            constexpr u32 kStatusCancelled = 0xC0000120u, kStatusUnsuccessful = 0xC0000001u;
            const u32 status = done_ok ? 0u
                : error == error_codes::ERROR_OPERATION_ABORTED ? kStatusCancelled
                                                                 : kStatusUnsuccessful;
            complete_overlapped_file_io(handle, done_ok ? count : 0u, overlapped, is_64bit, status,
                                        error);
        }).detach();
        if (bytes_returned != 0) (void)m_memory.write_u32(bytes_returned, 0);
        set_last_error(error_codes::ERROR_IO_PENDING);
        m.set_return(0);
        return;
    }

    u32 transferred = 0;
    const bool ok = m_file_manager != nullptr &&
        m_file_manager->device_io_control(
            handle, control_code, input, input_size, output, output_size,
            transferred);
    const bool hid_device=m_handle_table && m_handle_table->get_type(handle)==HandleType::HidDevice;
    if (bytes_returned != 0 && (ok || !hid_device) &&
        m_memory.write_u32(bytes_returned, transferred).is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    VITREO_TRACE("[device] DeviceIoControl(h=0x%x code=0x%08x in=%u "
                 "out=%u) -> %s bytes=%u gle=%u\n",
                 handle, control_code, input_size, output_size,
                 ok ? "TRUE" : "FALSE", transferred, get_last_error());
    m.set_return(ok ? 1 : 0);
}

} // namespace vitreo::winapi::kernel32

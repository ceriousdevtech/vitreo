// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdll_registration_file.cpp
/// @brief Extended ntdll export table, part 6 of 11: the Nt*/Zw* file calls.
///
/// A contiguous slice of the table that make_ntdll_ext_exports builds
/// (see ntdll_registration.cpp). The slice boundaries follow the table's
/// registration order, which matters: ordinals come from the
/// running `ordinal++` counter and ModuleManager derives the service
/// veneers from entry order. Do not reorder entries or call the parts out
/// of order.

#include "winapi/system/ntdll/ntdll_registration_parts.hpp"
#include "winapi/core/export_table.hpp"
#include <cstdio>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

// NTSTATUS NtSetInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS)
void ntdll_NtSetInformationFile(Marshaler& m, NtdllExtManager& mgr) {
            const Handle file_handle   = static_cast<Handle>(m.arg(0));
            const GuestAddr io_status  = m.arg_ptr(1);
            const GuestAddr info_ptr   = m.arg_ptr(2);
            const u32 info_length      = static_cast<u32>(m.arg(3));
            const u32 info_class       = static_cast<u32>(m.arg(4));

            // Read the info buffer from guest memory
            std::vector<u8> buf(info_length);
            if (info_length > 0 && info_ptr != 0) {
                (void)m.memory().read_bytes(info_ptr, buf.data(), info_length);
            }

            u32 status = mgr.nt_set_information_file(file_handle, info_class,
                                                      buf.data(), info_length);

            if (io_status != 0) {
                (void)m.write_u32(io_status, status);
                (void)m.write_ptr(
                    io_status + (m.cpu_is_64bit() ? 8 : 4), 0);
            }

            std::fprintf(stderr, "[ntdll] NtSetInformationFile(handle=0x%x, class=%u, len=%u) -> 0x%x\n",
                         file_handle, info_class, info_length, status);

            m.set_return(static_cast<u64>(status));
}

// NTSTATUS NtQueryInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS)
void ntdll_NtQueryInformationFile(Marshaler& m, NtdllExtManager& mgr) {
            const Handle file_handle   = static_cast<Handle>(m.arg(0));
            const GuestAddr io_status  = m.arg_ptr(1);
            const GuestAddr info_ptr   = m.arg_ptr(2);
            const u32 info_length      = static_cast<u32>(m.arg(3));
            const u32 info_class       = static_cast<u32>(m.arg(4));

            // Allocate buffer, call handler, write back to guest
            std::vector<u8> buf(info_length, 0);
            u32 produced = 0;
            u32 status = mgr.nt_query_information_file(file_handle, info_class,
                                                        buf.data(), info_length,
                                                        &produced);

            // STATUS_BUFFER_OVERFLOW is a warning, not an error: the fixed part
            // of the structure is filled in and the caller is expected to use
            // it. libuv's fs__stat_handle relies on exactly that.
            const bool wrote_data = status == nt_status::STATUS_SUCCESS ||
                                    status == nt_status::STATUS_BUFFER_OVERFLOW;
            // The rest of a larger buffer stays as it was.
            if (wrote_data && produced > 0 &&
                m.memory().write_bytes(info_ptr, buf.data(), produced).is_err()) {
                status = nt_status::STATUS_ACCESS_VIOLATION;
            }

            // An error leaves the status block alone
            // (nt_file_name_information_probe).
            const bool failed = status >= 0xC0000000u;
            if (io_status != 0 && !failed) {
                (void)m.write_u32(io_status, status);
                (void)m.write_ptr(io_status + (m.cpu_is_64bit() ? 8 : 4), produced);
            }

            std::fprintf(stderr, "[ntdll] NtQueryInformationFile(handle=0x%x, class=%u, len=%u) -> 0x%x\n",
                         file_handle, info_class, info_length, status);

            m.set_return(static_cast<u64>(status));
}

// The ordinals here are placeholders: append_file_exports gives each
// appended row the next value of the running `ordinal` counter, in row
// order, exactly as each `ordinal++` push did.
constexpr ExportRow<NtdllExtManager> kFileExports[] = {
    // NtCreateFile (11 args, stdcall_bytes=44)
    row<NtdllExtManager, ntdll::impl_NtCreateFile>("NtCreateFile", 0, 44),
    // NtOpenFile (6 args, stdcall_bytes=24)
    row<NtdllExtManager, ntdll::impl_NtOpenFile>("NtOpenFile", 0, 24),
    // NtQueryDirectoryFile (11 args, stdcall_bytes=44)
    row<NtdllExtManager, ntdll::impl_NtQueryDirectoryFile>("NtQueryDirectoryFile", 0, 44),
    row<NtdllExtManager, ntdll::impl_NtQueryDirectoryFile>("ZwQueryDirectoryFile", 0, 44),
    // NtReadFile (9 args, stdcall_bytes=36)
    row<NtdllExtManager, ntdll::impl_NtReadFile>("NtReadFile", 0, 36),
    // NtWriteFile (9 args, stdcall_bytes=36)
    row<NtdllExtManager, ntdll::impl_NtWriteFile>("NtWriteFile", 0, 36),
    // NtSetInformationFile (5 args, stdcall_bytes=20)
    row<NtdllExtManager, ntdll_NtSetInformationFile>("NtSetInformationFile", 0, 20),
    // NtQueryInformationFile (5 args, stdcall_bytes=20)
    row<NtdllExtManager, ntdll_NtQueryInformationFile>("NtQueryInformationFile", 0, 20),
    // NtDeviceIoControlFile (10 args, stdcall_bytes=40)
    // NTSTATUS NtDeviceIoControlFile(HANDLE FileHandle, HANDLE Event,
    //   PIO_APC_ROUTINE ApcRoutine, PVOID ApcContext,
    //   PIO_STATUS_BLOCK IoStatusBlock, ULONG IoControlCode,
    //   PVOID InputBuffer, ULONG InputBufferLength,
    //   PVOID OutputBuffer, ULONG OutputBufferLength)
    //
    // libuv's uv_winapi_init() resolves this by name and calls uv_fatal_error
    // when GetProcAddress returns NULL. A missing export is
    // FAST_FAIL_FATAL_APP_EXIT at startup.
    row<NtdllExtManager, ntdll::impl_NtDeviceIoControlFile>("NtDeviceIoControlFile", 0, 40),
    row<NtdllExtManager, ntdll::impl_NtDeviceIoControlFile>("ZwDeviceIoControlFile", 0, 40),
    // NtFsControlFile has NtDeviceIoControlFile's parameters; FSCTLs and
    // IOCTLs share one dispatch (device_io_control_impl).
    row<NtdllExtManager, ntdll::impl_NtDeviceIoControlFile>("NtFsControlFile", 0, 40),
    row<NtdllExtManager, ntdll::impl_NtDeviceIoControlFile>("ZwFsControlFile", 0, 40),
    // NtQueryVolumeInformationFile (5 args, stdcall_bytes=20)
    // NTSTATUS NtQueryVolumeInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID,
    //                                       ULONG, FS_INFORMATION_CLASS)
    row<NtdllExtManager, ntdll::impl_NtQueryVolumeInformationFile>("NtQueryVolumeInformationFile", 0, 20),
    row<NtdllExtManager, ntdll::impl_NtQueryVolumeInformationFile>("ZwQueryVolumeInformationFile", 0, 20),
};

}  // namespace

void append_file_exports(NtdllExtManager& mgr,
                         DllExports& exports, u16& ordinal) {
    const usize first = exports.entries.size();
    append_rows(exports, kFileExports, mgr);
    for (usize i = first; i < exports.entries.size(); ++i) {
        exports.entries[i].ordinal = ordinal++;
    }
}

} // namespace vitreo::winapi::ntdll

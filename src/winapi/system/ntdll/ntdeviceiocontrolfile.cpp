// SPDX-License-Identifier: LGPL-2.1-only

/// @file ntdeviceiocontrolfile.cpp
/// @brief NtDeviceIoControlFile and NtQueryVolumeInformationFile.
///
/// Both are resolved by name in libuv's uv_winapi_init(), which calls
/// uv_fatal_error() the moment GetProcAddress returns NULL for one of them.
/// That is a __fastfail(FAST_FAIL_FATAL_APP_EXIT), so the process used to die
/// roughly 30k instructions in, before any of its own code ran, with nothing
/// on screen.

#include "winapi/system/ntdll/ntdll_ext.hpp"
#include "winapi/system/ntdll/ntdll_internal.hpp"
#include "winapi/system/ntdll/ntdll.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/sync/sync.hpp"

#include <cstdio>

#include "capsule/vfs/host_filesystem.hpp"
#include "capsule/vfs/ntfs_store.hpp"

#include <cstring>
#include <optional>
#include <vector>

namespace vitreo::winapi::inline ntdll {

namespace {

/// Write the IO_STATUS_BLOCK a synchronous NT file call completes.
/// The block is { NTSTATUS Status (union with PVOID Pointer); ULONG_PTR
/// Information; }, so the Information field is pointer-sized and its offset
/// follows the pointer-sized first member.
void write_io_status(Marshaler& m, GuestAddr io_status, u32 status,
                     u64 information) {
    if (io_status == 0) return;
    (void)m.write_u32(io_status, status);
    (void)m.write_ptr(io_status + (m.cpu_is_64bit() ? 8 : 4), information);
}

/// NTSTATUS for a device request the capsule cannot carry out. Windows reports
/// the driver's status here; Vitreo has no driver, and STATUS_NOT_SUPPORTED is
/// the answer callers already handle (libuv maps it to UV_ENOSYS).
constexpr u32 kUnsupportedIoctl = nt_status::STATUS_NOT_SUPPORTED;


/// FS_INFORMATION_CLASS answers for a file on a capsule NTFS-view volume
/// (ntfs_volume_probe fsinfo: classes 1, 3, 5, 7 and 11 succeed; 2 is
/// STATUS_INVALID_INFO_CLASS, 6 STATUS_ACCESS_DENIED, 8 the object-ID
/// directory is absent, 9 and 10 invalid parameters). nullopt: not such a
/// volume, keep the generic answer.
std::optional<u32> query_ntfs_volume_class(Marshaler& m, FileManager& files,
                                           const std::string& path,
                                           GuestAddr info, u32 length, u32 info_class,
                                           GuestAddr io_status) {
    if (path.size() < 2 || path[1] != ':') return std::nullopt;
    auto resolved = files.vfs().resolve_components(std::string(1, path[0]) + ":\\");
    capsule::IFileSystem* fs = resolved.is_ok() ? resolved.value().first : nullptr;
    capsule::HostFileSystem* host = fs ? fs->as_host_filesystem() : nullptr;
    if (!host || !host->ntfs_store()) return std::nullopt;
    capsule::VolumeInfo vi;
    if (!host->volume_info(vi)) return std::nullopt;
    std::vector<u8> b;
    usize fixed = 0;
    auto p32 = [&](usize o, u32 v) { std::memcpy(b.data() + o, &v, 4); };
    auto p64 = [&](usize o, u64 v) { std::memcpy(b.data() + o, &v, 8); };
    const u64 total = vi.total_bytes / 4096, avail = vi.available_bytes / 4096, free = vi.free_bytes / 4096;
    switch (info_class) {
        case 1: {  // FILE_FS_VOLUME_INFORMATION
            const std::u16string label = capsule::ntfs::utf16_name(vi.label);
            fixed = 18;
            b.assign(18 + label.size() * 2, 0);
            p64(0, host->ntfs_store()->created_time());
            p32(8, static_cast<u32>(host->ntfs_store()->serial64()));
            p32(12, static_cast<u32>(label.size() * 2));
            b[16] = 0;  // object IDs are not supported
            std::memcpy(b.data() + 18, label.data(), label.size() * 2);
            break;
        }
        case 3:  // FILE_FS_SIZE_INFORMATION
            fixed = 24; b.assign(24, 0);
            p64(0, total); p64(8, avail); p32(16, 8); p32(20, 512);
            break;
        case 5: {  // FILE_FS_ATTRIBUTE_INFORMATION
            const std::u16string name = u"NTFS";
            fixed = 12; b.assign(12 + 8, 0);
            p32(0, vi.filesystem_flags); p32(4, vi.max_component_length); p32(8, 8);
            std::memcpy(b.data() + 12, name.data(), 8);
            break;
        }
        case 7:  // FILE_FS_FULL_SIZE_INFORMATION
            fixed = 32; b.assign(32, 0);
            p64(0, total); p64(8, avail); p64(16, free); p32(24, 8); p32(28, 512);
            break;
        case 11:  // FILE_FS_SECTOR_SIZE_INFORMATION
            fixed = 28; b.assign(28, 0);
            p32(0, 512); p32(4, 4096); p32(8, 4096); p32(12, 4096);
            // SSINFO_FLAGS_ALIGNED_DEVICE | PARTITION_ALIGNED_ON_DEVICE |
            // NO_SEEK_PENALTY; no TRIM (NTFS_EXTENDED_VOLUME_DATA trims 0).
            p32(16, 0x7);
            break;
        case 2: write_io_status(m, io_status, 0xC0000003u, 0); return 0xC0000003u;
        case 6: write_io_status(m, io_status, 0xC0000022u, 0); return 0xC0000022u;
        case 8: write_io_status(m, io_status, 0xC0000034u, 0); return 0xC0000034u;
        case 9: case 10: write_io_status(m, io_status, 0xC000000Du, 0); return 0xC000000Du;
        default: return std::nullopt;
    }
    if (info == 0 || length < fixed) {
        write_io_status(m, io_status, nt_status::STATUS_INFO_LENGTH_MISMATCH, 0);
        return nt_status::STATUS_INFO_LENGTH_MISMATCH;
    }
    const usize n = std::min<usize>(length, b.size());
    if (m.memory().write_bytes(info, b.data(), n).is_err()) {
        write_io_status(m, io_status, nt_status::STATUS_ACCESS_VIOLATION, 0);
        return nt_status::STATUS_ACCESS_VIOLATION;
    }
    const u32 st = n < b.size() ? 0x80000005u : 0u;
    write_io_status(m, io_status, st, n);
    return st;
}

} // namespace

void ntdll::impl_NtDeviceIoControlFile(Marshaler& m, NtdllExtManager& mgr) {
    // NTSTATUS NtDeviceIoControlFile(
    //   HANDLE FileHandle, HANDLE Event, PIO_APC_ROUTINE ApcRoutine,
    //   PVOID ApcContext, PIO_STATUS_BLOCK IoStatusBlock,
    //   ULONG IoControlCode, PVOID InputBuffer, ULONG InputBufferLength,
    //   PVOID OutputBuffer, ULONG OutputBufferLength)
    const Handle file_handle  = static_cast<Handle>(m.arg(0));
    const Handle event        = static_cast<Handle>(m.arg(1));
    const GuestAddr apc       = m.arg_ptr(2);
    (void)m.arg_ptr(3);                       // ApcContext
    const GuestAddr io_status = m.arg_ptr(4);
    const u32 control_code    = static_cast<u32>(m.arg(5));
    const GuestAddr input     = m.arg_ptr(6);
    const u32 input_length    = static_cast<u32>(m.arg(7));
    const GuestAddr output    = m.arg_ptr(8);
    const u32 output_length   = static_cast<u32>(m.arg(9));

    // A socket handle is a handle to the AFD driver; its requests complete
    // through the Winsock layer (Event, ApcRoutine, completion port).
    if (const auto& sockets = mgr.socket_device_control(); sockets) {
        if (const auto status = sockets(m, file_handle, control_code, input, input_length, output,
                                        output_length, io_status, m.arg_ptr(3), event, apc)) {
            VITREO_TRACE("[ntdll] NtDeviceIoControlFile(socket=0x%x, code=0x%08x, in=%u) -> 0x%x\n",
                         file_handle, control_code, input_length, *status);
            m.set_return(static_cast<u64>(*status));
            return;
        }
    }

    FileManager* files = mgr.file_manager();
    if (files == nullptr) {
        write_io_status(m, io_status, nt_status::STATUS_INVALID_HANDLE, 0);
        m.set_return(nt_status::STATUS_INVALID_HANDLE);
        return;
    }

    // The kernel32 DeviceIoControl path is the same device dispatch; going
    // through it keeps one implementation of every IOCTL Vitreo serves.
    const bool hid=files->handle_table().get_type(file_handle)==HandleType::HidDevice;
    if(hid && (apc || event)) {
        static std::once_flag once;
        std::call_once(once,[]{std::fprintf(stderr,"[vitreo] UNIMPLEMENTED ntdll!NtDeviceIoControlFile: HID explicit-event/APC control completion\n");});
        m.set_return(kUnsupportedIoctl);return;
    }
    if(hid && !m.memory().guest_can_write(io_status,m.cpu_is_64bit() ? 16u:8u)) {
        m.set_return(nt_status::STATUS_ACCESS_VIOLATION);return;
    }
    const u32 saved_error=get_last_error();
    u32 transferred = 0;
    const bool ok = files->device_io_control(
        file_handle, control_code, input, input_length, output, output_length,
        transferred);

    u32 status = nt_status::STATUS_SUCCESS;
    if(hid && !ok) {
        const auto error=get_last_error();
        status=error==error_codes::ERROR_INVALID_PARAMETER ? nt_status::STATUS_INVALID_PARAMETER :
            error==error_codes::ERROR_INVALID_USER_BUFFER ? hid_sdk::kSTATUS_INVALID_BUFFER_SIZE :
            error==error_codes::ERROR_NOACCESS ? nt_status::STATUS_ACCESS_VIOLATION :
            error==error_codes::ERROR_INVALID_HANDLE ? nt_status::STATUS_INVALID_HANDLE : kUnsupportedIoctl;
        // Windows oracle: immediate NT_ERROR leaves both IOSB members alone.
        set_last_error(saved_error);m.set_return(status);return;
    }
    if(hid) set_last_error(saved_error);
    if (!ok) {
        // device_io_control reports a Win32 error. The volume and NTFS
        // controls fail with errors whose NTSTATUS is fixed by ntstatus.h;
        // ERROR_MORE_DATA is the STATUS_BUFFER_OVERFLOW warning, which still
        // returns the bytes copied. Anything else is "this device cannot".
        switch (get_last_error()) {
            case error_codes::ERROR_INVALID_HANDLE: status = nt_status::STATUS_INVALID_HANDLE; break;
            case error_codes::ERROR_MORE_DATA: status = 0x80000005u; break;            // STATUS_BUFFER_OVERFLOW
            case error_codes::ERROR_INSUFFICIENT_BUFFER: status = 0xC0000023u; break;  // STATUS_BUFFER_TOO_SMALL
            case error_codes::ERROR_INVALID_PARAMETER: status = 0xC000000Du; break;
            case error_codes::ERROR_ACCESS_DENIED: status = 0xC0000022u; break;
            case error_codes::ERROR_INVALID_FUNCTION: status = 0xC0000010u; break;     // STATUS_INVALID_DEVICE_REQUEST
            case error_codes::ERROR_HANDLE_EOF: status = 0xC0000011u; break;           // STATUS_END_OF_FILE
            case error_codes::ERROR_NOT_LOCKED: status = 0xC000002Au; break;
            case error_codes::ERROR_WRITE_PROTECT: status = 0xC00000A2u; break;        // STATUS_MEDIA_WRITE_PROTECTED
            case error_codes::ERROR_INVALID_USER_BUFFER: status = 0xC00000E8u; break;
            case 1179: status = 0xC00002B8u; break;                                    // STATUS_JOURNAL_NOT_ACTIVE
            case 1181: status = 0xC00002CFu; break;                                    // STATUS_JOURNAL_ENTRY_DELETED
            default: status = kUnsupportedIoctl; break;
        }
        if (status != 0x80000005u) transferred = 0;
    }

    write_io_status(m, io_status, status, transferred);

    // A synchronous completion still signals the caller's event; the APC is
    // only queued for a pending request, and nothing here ever pends.
    if (status == nt_status::STATUS_SUCCESS && event != NULL_HANDLE &&
        mgr.sync_manager() != nullptr) {
        (void)mgr.sync_manager()->set_event(event);
    }
    (void)apc;

    VITREO_TRACE("[ntdll] NtDeviceIoControlFile(handle=0x%x, code=0x%08x, "
                 "in=%u, out=%u) -> 0x%x bytes=%u\n",
                 file_handle, control_code, input_length, output_length,
                 status, transferred);
    m.set_return(static_cast<u64>(status));
}

void ntdll::impl_NtQueryVolumeInformationFile(Marshaler& m,
                                              NtdllExtManager& mgr) {
    // NTSTATUS NtQueryVolumeInformationFile(HANDLE FileHandle,
    //   PIO_STATUS_BLOCK IoStatusBlock, PVOID FsInformation, ULONG Length,
    //   FS_INFORMATION_CLASS FsInformationClass)
    const Handle file_handle  = static_cast<Handle>(m.arg(0));
    const GuestAddr io_status = m.arg_ptr(1);
    const GuestAddr info      = m.arg_ptr(2);
    const u32 length          = static_cast<u32>(m.arg(3));
    const u32 info_class      = static_cast<u32>(m.arg(4));

    constexpr u32 FileFsDeviceInformation = 4;

    // FILE_DEVICE_* from winioctl.h. libuv's uv_guess_handle() switches on
    // exactly these to decide whether a descriptor is a file, a pipe or a tty,
    // so reporting one type for every handle would misclassify stdio.
    constexpr u32 FILE_DEVICE_CD_ROM     = 0x00000002;
    constexpr u32 FILE_DEVICE_DISK       = 0x00000007;
    constexpr u32 FILE_DEVICE_NAMED_PIPE = 0x00000011;
    constexpr u32 FILE_DEVICE_UNKNOWN    = 0x00000022;
    constexpr u32 FILE_DEVICE_CONSOLE    = 0x00000050;

    FileManager* files = mgr.file_manager();
    if (files == nullptr) {
        write_io_status(m, io_status, nt_status::STATUS_INVALID_HANDLE, 0);
        m.set_return(nt_status::STATUS_INVALID_HANDLE);
        return;
    }

    if (info_class != FileFsDeviceInformation &&
        files->handle_table().get_type(file_handle) == HandleType::File) {
        // A handle NtCreateFile/NtOpenFile made is tracked by this manager,
        // one CreateFileW made by kernel32's; both name the file the same way.
        std::string path = files->path_for_handle(file_handle);
        if (path.empty()) path = mgr.nt_path_for_handle(file_handle);
        if (auto st = query_ntfs_volume_class(m, *files, path, info, length, info_class, io_status)) {
            m.set_return(*st);
            return;
        }
    }
    if (info_class != FileFsDeviceInformation) {
        // Volume label, size and attribute classes are answered by the
        // kernel32 volume APIs, which take a path rather than a handle.
        // STATUS_NOT_IMPLEMENTED specifically, not STATUS_NOT_SUPPORTED: NT
        // returns it for a filesystem that does not implement the class, and
        // libuv's fs__stat_handle special-cases it (st_dev = 0) while treating
        // every other error status as a failed stat.
        VITREO_TRACE("[ntdll] NtQueryVolumeInformationFile(handle=0x%x, "
                     "class=%u) -> STATUS_NOT_IMPLEMENTED\n",
                     file_handle, info_class);
        write_io_status(m, io_status, nt_status::STATUS_NOT_IMPLEMENTED, 0);
        m.set_return(nt_status::STATUS_NOT_IMPLEMENTED);
        return;
    }

    // FILE_FS_DEVICE_INFORMATION { DEVICE_TYPE DeviceType; ULONG Characteristics; }
    constexpr u32 kDeviceInfoSize = 8;
    if (info == 0 || length < kDeviceInfoSize) {
        write_io_status(m, io_status, nt_status::STATUS_INFO_LENGTH_MISMATCH, 0);
        m.set_return(nt_status::STATUS_INFO_LENGTH_MISMATCH);
        return;
    }

    u32 device_type = 0;
    switch (files->handle_table().get_type(file_handle)) {
        case HandleType::File:          device_type = FILE_DEVICE_DISK; break;
        case HandleType::Pipe:
        case HandleType::Mailslot:      device_type = FILE_DEVICE_NAMED_PIPE; break;
        case HandleType::ConsoleInput:
        case HandleType::ConsoleOutput: device_type = FILE_DEVICE_CONSOLE; break;
        case HandleType::Device:        device_type = FILE_DEVICE_UNKNOWN; break;
        default:
            write_io_status(m, io_status, nt_status::STATUS_INVALID_HANDLE, 0);
            VITREO_TRACE("[ntdll] NtQueryVolumeInformationFile(handle=0x%x) -> "
                         "STATUS_INVALID_HANDLE\n", file_handle);
            m.set_return(nt_status::STATUS_INVALID_HANDLE);
            return;
    }
    (void)FILE_DEVICE_CD_ROM;

    (void)m.write_u32(info, device_type);
    (void)m.write_u32(info + 4, 0);   // Characteristics: no removable media
    write_io_status(m, io_status, nt_status::STATUS_SUCCESS, kDeviceInfoSize);

    VITREO_TRACE("[ntdll] NtQueryVolumeInformationFile(handle=0x%x) -> "
                 "device_type=0x%x\n", file_handle, device_type);
    m.set_return(nt_status::STATUS_SUCCESS);
}

} // namespace vitreo::winapi::ntdll

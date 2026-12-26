// SPDX-License-Identifier: LGPL-2.1-only

/// @file backup_streams.cpp
/// @brief BackupRead / BackupSeek: a file's streams as WIN32_STREAM_ID records.
///
/// Learn (winbase.h BackupRead, BackupSeek, WIN32_STREAM_ID): the backup data
/// of a file or directory is a sequence of streams, each a WIN32_STREAM_ID
/// header (dwStreamId, dwStreamAttributes, Size, dwStreamNameSize: 20 bytes,
/// then the name) followed by Size bytes of data. *lpContext starts NULL, is
/// allocated by the first call and freed by the bAbort call; a call that
/// returns TRUE with zero bytes read means everything has been read.
/// BackupSeek moves forward inside the current stream's data, never across a
/// header.
///
/// Measured on Windows 11 (tools/oracle_probe/backup_read_probe.c,
/// tests/oracle_data/backup_read_probe{32,64}.expected; x86 and x64
/// identical):
///  - Streams, in order: BACKUP_SECURITY_DATA (attributes
///    STREAM_CONTAINS_SECURITY) when bProcessSecurity is TRUE, then
///    BACKUP_DATA (attributes 0) for a file with data, then one
///    BACKUP_ALTERNATE_DATA per named stream (name ":name:$DATA"). An empty
///    file or a directory has no BACKUP_DATA stream. Records are packed: no
///    padding between them.
///  - Each call fills the buffer across header and stream boundaries; the
///    unnamed data is read from offset 0 whatever the file pointer was, and
///    the file pointer is left after the bytes read.
///  - The end-of-data call (TRUE, 0 bytes) sets the last error to
///    ERROR_ACCESS_DENIED, and so does freeing a context with bAbort; bAbort
///    with *lpContext NULL is TRUE and touches nothing. nNumberOfBytesToRead
///    0 is TRUE with 0 bytes and allocates no context.
///  - A handle that is not a file (NULL, INVALID_HANDLE_VALUE, an event):
///    FALSE, ERROR_INVALID_HANDLE, *lpNumberOfBytesRead 0, no context. A
///    handle without read access emits the BACKUP_DATA header, then fails
///    the data read: FALSE, ERROR_ACCESS_DENIED, the header's 20 bytes
///    counted.
///  - BackupSeek inside a stream's data moves forward and reports the bytes
///    skipped (TRUE); asking for more than remains skips the rest, reports
///    it, and fails with ERROR_SEEK, leaving the next header to read. At a
///    header (or inside one), at the end, or with *lpContext NULL it fails
///    with the last error untouched and reports 0.
///
/// The capsule VFS has no named data streams (FindFirstStreamW reports the
/// unnamed one only), so no BACKUP_ALTERNATE_DATA stream is ever produced.
/// The security descriptor is the one GetFileSecurity reports for the file
/// (owner, group, DACL; the SACL too when the handle has
/// ACCESS_SYSTEM_SECURITY).

#include "winapi/kernel32/kernel32_ext.hpp"
#include "winapi/kernel32/kernel32_ext_registration_parts.hpp"
#include "winapi/kernel32/memory/global_local.hpp"
#include "winapi/advapi32/security/named_security.hpp"
#include "winapi/advapi32/security/security_internal.hpp"
#include "winapi/core/export_table.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "capsule/vfs/vfs.hpp"

#include <algorithm>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace vitreo::winapi::inline kernel32 {

namespace {

// winbase.h / winnt.h.
constexpr u32 BACKUP_DATA = 0x00000001;
constexpr u32 BACKUP_SECURITY_DATA = 0x00000003;
constexpr u32 STREAM_CONTAINS_SECURITY = 0x00000002;
constexpr u32 ACCESS_SYSTEM_SECURITY = 0x01000000;
constexpr u32 kStreamHeaderSize = 20;  // through dwStreamNameSize

struct BackupStream {
    std::vector<u8> header;  ///< WIN32_STREAM_ID up to cStreamName, plus the name
    u64 data_size = 0;
    bool file_data = false;  ///< data comes from the file; else from `bytes`
    std::vector<u8> bytes;   ///< in-memory data (the security descriptor)
};

struct BackupContext {
    Handle file = 0;
    std::vector<BackupStream> streams;
    usize index = 0;  ///< current stream
    u64 offset = 0;   ///< bytes of the current stream (header + data) consumed
};

std::mutex g_backup_mutex;
std::unordered_map<GuestAddr, BackupContext> g_backup_contexts;

std::vector<u8> stream_header(u32 id, u32 attributes, u64 size) {
    std::vector<u8> h(kStreamHeaderSize, 0);
    auto put32 = [&h](usize at, u32 v) {
        for (usize i = 0; i < 4; ++i) h[at + i] = static_cast<u8>(v >> (8 * i));
    };
    put32(0, id);
    put32(4, attributes);
    put32(8, static_cast<u32>(size));
    put32(12, static_cast<u32>(size >> 32));
    put32(16, 0);  // dwStreamNameSize: unnamed
    return h;
}

/// The file's security descriptor as GetFileSecurity builds it.
std::optional<std::vector<u8>> file_security(capsule::Vfs& vfs, const std::string& path,
                                             u32 info) {
    std::vector<u8> descriptor;
    bool found = false;
    u32 error = 0;
    if (!advapi32::load_security_descriptor(vfs, path, descriptor, found, error)) return std::nullopt;
    if (!found) {
        return advapi32::make_default_null_dacl_sd(/*include_owner=*/true, /*include_group=*/true,
                                                   /*dacl_present=*/true);
    }
    named_sd::Parts parts;
    if (!named_sd::parse_sd(descriptor, parts)) return std::nullopt;
    return named_sd::build_sd(parts, info);
}

/// The streams of @p h, or nullopt when it is not a file or directory handle.
std::optional<std::vector<BackupStream>> collect_streams(Kernel32ExtManager& mgr, Handle h,
                                                         bool security) {
    FileManager* files = mgr.file_manager();
    if (files == nullptr || h == 0) return std::nullopt;
    const capsule::FileHandle vfs_handle = files->vfs_handle_for(h);
    if (vfs_handle == capsule::INVALID_FILE_HANDLE) return std::nullopt;
    auto info = mgr.vfs().stat_handle(vfs_handle);
    if (info.is_err()) return std::nullopt;
    std::vector<BackupStream> streams;
    if (security) {
        u32 what = named_sd::kOwner | named_sd::kGroup | named_sd::kDacl;
        const u32 access = files->handle_table().get_access(h);
        if ((access & ACCESS_SYSTEM_SECURITY) != 0) what |= named_sd::kSacl;
        if (auto sd = file_security(mgr.vfs(), files->path_for_handle(h), what)) {
            BackupStream s;
            s.header = stream_header(BACKUP_SECURITY_DATA, STREAM_CONTAINS_SECURITY, sd->size());
            s.data_size = sd->size();
            s.bytes = std::move(*sd);
            streams.push_back(std::move(s));
        }
    }
    const bool directory =
        (info.value().attributes & capsule::FileAttributes::Directory) == capsule::FileAttributes::Directory;
    if (!directory && info.value().size > 0) {
        BackupStream s;
        s.header = stream_header(BACKUP_DATA, 0, info.value().size);
        s.data_size = info.value().size;
        s.file_data = true;
        streams.push_back(std::move(s));
    }
    return streams;
}

/// Step past streams whose header and data are fully consumed, so the
/// context always points at unread bytes (or the end).
void settle(BackupContext& ctx) {
    while (ctx.index < ctx.streams.size() &&
           ctx.offset >= ctx.streams[ctx.index].header.size() + ctx.streams[ctx.index].data_size) {
        ++ctx.index;
        ctx.offset = 0;
    }
}

GuestAddr allocate_context_block(Kernel32ExtManager& mgr) {
    GlobalLocalManager* gl = mgr.global_local_manager();
    if (gl == nullptr) return 0;
    return static_cast<GuestAddr>(gl->global_alloc(GMEM_FIXED | GMEM_ZEROINIT, 16, /*local=*/true));
}

void free_context_block(Kernel32ExtManager& mgr, GuestAddr block) {
    if (GlobalLocalManager* gl = mgr.global_local_manager()) (void)gl->global_free(block);
}

// BOOL BackupRead(HANDLE hFile, LPBYTE lpBuffer, DWORD nNumberOfBytesToRead,
//     LPDWORD lpNumberOfBytesRead, BOOL bAbort, BOOL bProcessSecurity,
//     LPVOID* lpContext) -- 28.
void kernel32_BackupRead(Marshaler& m, Kernel32ExtManager& mgr) {
    const Handle h = static_cast<Handle>(m.arg(0));
    const GuestAddr buffer = m.arg_ptr(1);
    const u32 to_read = m.arg32(2);
    const GuestAddr read_out = m.arg_ptr(3);
    const bool abort = m.arg32(4) != 0;
    const bool security = m.arg32(5) != 0;
    const GuestAddr context_slot = m.arg_ptr(6);
    auto fail = [&m](u32 err) {
        set_last_error(err);
        m.set_return(0);
    };
    if (context_slot == 0) return fail(error_codes::ERROR_NOACCESS);
    auto slot = m.read_ptr(context_slot);
    if (slot.is_err()) return fail(error_codes::ERROR_NOACCESS);
    const GuestAddr context = static_cast<GuestAddr>(slot.value());

    if (abort) {
        if (context != 0) {
            bool known = false;
            {
                std::lock_guard<std::mutex> lock(g_backup_mutex);
                known = g_backup_contexts.erase(context) != 0;
            }
            if (known) free_context_block(mgr, context);
            set_last_error(error_codes::ERROR_ACCESS_DENIED);
        }
        m.set_return(1);
        return;
    }
    if (read_out == 0) return fail(error_codes::ERROR_NOACCESS);

    std::unique_lock<std::mutex> lock(g_backup_mutex);
    BackupContext* ctx = nullptr;
    if (context != 0) {
        auto it = g_backup_contexts.find(context);
        if (it == g_backup_contexts.end()) {
            lock.unlock();
            (void)m.write_u32(read_out, 0);
            return fail(error_codes::ERROR_INVALID_PARAMETER);
        }
        ctx = &it->second;
    } else {
        lock.unlock();
        auto streams = collect_streams(mgr, h, security);
        if (!streams) {
            (void)m.write_u32(read_out, 0);
            return fail(error_codes::ERROR_INVALID_HANDLE);
        }
        if (to_read == 0) {
            (void)m.write_u32(read_out, 0);
            m.set_return(1);
            return;
        }
        const GuestAddr block = allocate_context_block(mgr);
        if (block == 0) return fail(error_codes::ERROR_NOT_ENOUGH_MEMORY);
        if (m.write_ptr(context_slot, block).is_err()) {
            free_context_block(mgr, block);
            return fail(error_codes::ERROR_NOACCESS);
        }
        lock.lock();
        BackupContext fresh;
        fresh.file = h;
        fresh.streams = std::move(*streams);
        ctx = &(g_backup_contexts[block] = std::move(fresh));
    }

    u32 produced = 0;
    while (produced < to_read && ctx->index < ctx->streams.size()) {
        BackupStream& s = ctx->streams[ctx->index];
        const u64 header_size = s.header.size();
        if (ctx->offset < header_size) {
            const u32 n = static_cast<u32>(std::min<u64>(header_size - ctx->offset, to_read - produced));
            if (m.memory().write_bytes(buffer + produced, s.header.data() + ctx->offset, n).is_err()) {
                lock.unlock();
                (void)m.write_u32(read_out, produced);
                return fail(error_codes::ERROR_NOACCESS);
            }
            produced += n;
            ctx->offset += n;
            continue;
        }
        const u64 data_pos = ctx->offset - header_size;
        if (data_pos >= s.data_size) {
            ++ctx->index;
            ctx->offset = 0;
            continue;
        }
        const u32 n = static_cast<u32>(std::min<u64>(s.data_size - data_pos, to_read - produced));
        u32 got = 0;
        if (s.file_data) {
            FileManager* files = mgr.file_manager();
            if (files == nullptr ||
                !files->read_file_at(ctx->file, buffer + produced, n, 0, data_pos, &got,
                                     /*advance_pointer=*/true)) {
                const u32 err = get_last_error();
                lock.unlock();
                (void)m.write_u32(read_out, produced);
                return fail(err != 0 ? err : error_codes::ERROR_READ_FAULT);
            }
            if (got == 0) {
                // The file shrank under the backup: its data ends here.
                s.data_size = data_pos;
                continue;
            }
        } else {
            if (m.memory().write_bytes(buffer + produced, s.bytes.data() + data_pos, n).is_err()) {
                lock.unlock();
                (void)m.write_u32(read_out, produced);
                return fail(error_codes::ERROR_NOACCESS);
            }
            got = n;
        }
        produced += got;
        ctx->offset += got;
    }
    settle(*ctx);
    lock.unlock();
    (void)m.write_u32(read_out, produced);
    if (produced == 0) set_last_error(error_codes::ERROR_ACCESS_DENIED);
    m.set_return(1);
}

// BOOL BackupSeek(HANDLE hFile, DWORD dwLowBytesToSeek, DWORD
//     dwHighBytesToSeek, LPDWORD lpdwLowByteSeeked, LPDWORD
//     lpdwHighByteSeeked, LPVOID* lpContext) -- 24.
void kernel32_BackupSeek(Marshaler& m, Kernel32ExtManager&) {
    (void)m.arg(0);
    const u64 request = static_cast<u64>(m.arg32(1)) | (static_cast<u64>(m.arg32(2)) << 32);
    const GuestAddr low_out = m.arg_ptr(3);
    const GuestAddr high_out = m.arg_ptr(4);
    const GuestAddr context_slot = m.arg_ptr(5);
    auto report = [&m, low_out, high_out](u64 moved) {
        (void)m.write_u32(low_out, static_cast<u32>(moved));
        (void)m.write_u32(high_out, static_cast<u32>(moved >> 32));
    };
    if (low_out == 0 || high_out == 0 || context_slot == 0) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    auto slot = m.read_ptr(context_slot);
    if (slot.is_err()) {
        set_last_error(error_codes::ERROR_NOACCESS);
        m.set_return(0);
        return;
    }
    std::lock_guard<std::mutex> lock(g_backup_mutex);
    auto it = g_backup_contexts.find(static_cast<GuestAddr>(slot.value()));
    if (it == g_backup_contexts.end() || it->second.index >= it->second.streams.size()) {
        report(0);
        m.set_return(0);
        return;
    }
    BackupContext& ctx = it->second;
    settle(ctx);
    if (ctx.index >= ctx.streams.size()) {
        report(0);
        m.set_return(0);
        return;
    }
    BackupStream& s = ctx.streams[ctx.index];
    const u64 header_size = s.header.size();
    if (ctx.offset < header_size) {
        report(0);
        m.set_return(0);
        return;
    }
    const u64 remaining = s.data_size - (ctx.offset - header_size);
    if (request <= remaining) {
        ctx.offset += request;
        settle(ctx);
        report(request);
        m.set_return(1);
        return;
    }
    ++ctx.index;
    ctx.offset = 0;
    report(remaining);
    set_last_error(error_codes::ERROR_SEEK);
    m.set_return(0);
}

constexpr ExportRow<Kernel32ExtManager> kBackupStreamExports[] = {
    row<Kernel32ExtManager, kernel32_BackupRead>("BackupRead", 0, 28),
    row<Kernel32ExtManager, kernel32_BackupSeek>("BackupSeek", 0, 24),
};

}  // namespace

void append_backup_stream_exports(Kernel32ExtManager& mgr, DllExports& exports) {
    append_rows(exports, kBackupStreamExports, mgr);
}

}  // namespace vitreo::winapi::kernel32

// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_kernel_stream.cpp
/// @brief FILE streams whose bytes move through a HANDLE descriptor.
///
/// A Windows FILE stream sits on a descriptor, and a descriptor on a HANDLE
/// (Learn _fdopen, _open_osfhandle). Streams over capsule files keep their
/// VFS handle; a stream over a pipe or device descriptor (_fdopen of a
/// _pipe / _open_osfhandle descriptor, and every _popen stream) has none,
/// so its reads and writes are the descriptor's: ReadFile / WriteFile on the
/// HANDLE with the descriptor's translation mode, exactly what _read and
/// _write do for it. Measured with tools/oracle_probe/batch_process_probe.c
/// (tests/oracle_data/batch_process_probe{32,64}.expected, x86 = x64):
///  * text descriptors fold CR LF to LF and end the input at Ctrl+Z (emit_rt,
///    and fdopen "rb" over a text _pipe descriptor), write LF as CR LF and
///    pass CR and Ctrl+Z through (sink_wt); binary moves bytes unchanged;
///  * a broken pipe is end of file;
///  * fseek drops the buffered input and succeeds with 0, ftell is the
///    offset into the current buffer (ftell, fseek_*, ftell_after2).
/// The blocking ReadFile / WriteFile run outside the stdio state lock, as
/// _read and _write do for a pipe descriptor that no stream aliases: only
/// this stream waits.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/io/crt_stdio_text_read.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/system/ntdll/object/handle.hpp"
#include "winapi/system/ntdll/error/error.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

using ReadResult = Result<usize, capsule::VfsError>;

LowIoFd* kernel_descriptor(const VfsFile& vf) {
    auto it = stdio_arena().descriptors.find(vf.kernel_fd);
    if (it == stdio_arena().descriptors.end() || !it->second.kernel_io) return nullptr;
    return &it->second;
}

/// ReadFile into @p dst through a CRT-heap bounce buffer (ReadFile fills
/// guest memory). -1 on failure; 0 at end of file or a broken pipe.
i64 kernel_raw_read(LowIoFd& entry, FileManager& files, u8* dst, u32 count) {
    CrtMemoryManager* crt = stdio_arena().memory_manager;
    if (crt == nullptr || count == 0) return count == 0 ? 0 : -1;
    const GuestAddr scratch = crt->crt_malloc(count);
    if (scratch == 0) return -1;
    const Handle handle = entry.os_handle;
    u32 got = 0;
    const bool ok = stdio_host_call(
        [&] { return files.read_file(handle, scratch, count, 0, &got); });
    const u32 error = ok ? 0u : get_last_error();
    i64 result = -1;
    if (ok) {
        result = got == 0 || crt->guest_memory().read_bytes(scratch, dst, got).is_ok()
            ? static_cast<i64>(got) : -1;
    } else if (error == error_codes::ERROR_BROKEN_PIPE) {
        result = 0;
    }
    crt->crt_free(scratch);
    return result;
}

}  // namespace

ReadResult stream_io_read(capsule::Vfs& vfs, VfsFile& vf, std::span<u8> dst) {
    if (!stream_is_kernel(vf)) return vfs.read(vf.raw_handle, dst);
    if (dst.empty()) return ReadResult::ok(0);
    LowIoFd* entry = kernel_descriptor(vf);
    if (entry == nullptr || vf.kernel_files == nullptr) {
        return ReadResult::err(capsule::VfsError::InvalidHandle);
    }
    FileManager& files = *vf.kernel_files;
    const u32 count = static_cast<u32>(std::min<usize>(dst.size(), 0x7FFFFFFFu));
    i64 got = 0;
    if (entry->text_mode) {
        // The descriptor's own text translation (as _read): CR LF -> LF,
        // Ctrl+Z ends the input; a pipe or device cannot rewind a peeked
        // byte, so it is kept as the descriptor's lookahead.
        const i32 mode = entry->translation_mode;
        const bool unicode = mode != kStdModeBinary && mode != kStdModeText;
        got = read_translated_text(
            dst.data(), count, entry->text_eof, entry->unicode_lookahead,
            /*seekable=*/false, unicode,
            [&](u8* bytes, u32 size) -> i64 {
                // The descriptor may be erased while the read waits.
                LowIoFd* live = kernel_descriptor(vf);
                return live == nullptr ? -1 : kernel_raw_read(*live, files, bytes, size);
            },
            [](i64) { return false; });
    } else {
        got = kernel_raw_read(*entry, files, dst.data(), count);
    }
    if (got < 0) return ReadResult::err(capsule::VfsError::ReadError);
    return ReadResult::ok(static_cast<usize>(got));
}

usize stream_raw_read_some(capsule::Vfs& vfs, VfsFile& vf, std::span<u8> dst) {
    if (!stream_is_kernel(vf)) return stream_raw_read(vfs, vf, dst);
    if (const usize pending = pending_read_ahead(vf); pending != 0) {
        const usize take = std::min(pending, dst.size());
        std::memcpy(dst.data(), vf.read_ahead.data() + vf.read_ahead_pos, take);
        vf.read_ahead_pos += take;
        return take;
    }
    auto got = stream_io_read(vfs, vf, dst);
    const usize n = got.is_ok() ? got.value() : 0;
    vf.kernel_block = n;
    return n;
}

ReadResult stream_read(capsule::Vfs& vfs, VfsFile& vf, std::span<u8> dst) {
    (void)stream_handle(vfs, vf);
    return stream_io_read(vfs, vf, dst);
}

ReadResult stream_write(capsule::Vfs& vfs, VfsFile& vf, std::span<const u8> src) {
    vf.written = true;
    const capsule::FileHandle handle = stream_write_handle(vfs, vf);
    if (!stream_is_kernel(vf)) return vfs.write(handle, src);
    if (!capsule::has_access(vf.access, capsule::AccessMode::Write)) {
        // A "r" pipe stream refuses output: EOF and EBADF from every writer
        // (write_on_read: fputs -1, errno 9).
        set_stream_error(vf, true);
        if (CrtMemoryManager* crt = stdio_arena().memory_manager) crt->set_errno(EBADF_VALUE);
        return ReadResult::err(capsule::VfsError::AccessDenied);
    }
    if (src.empty()) return ReadResult::ok(0);
    LowIoFd* entry = kernel_descriptor(vf);
    if (entry == nullptr || vf.kernel_files == nullptr) {
        return ReadResult::err(capsule::VfsError::InvalidHandle);
    }
    // The descriptor's translation, as _write (LF -> CR LF in ANSI text).
    const auto encoded = entry->text_mode ? lowio_encode(entry->translation_mode, src)
                                          : std::optional<std::vector<u8>>(
                                                std::vector<u8>(src.begin(), src.end()));
    if (!encoded) return ReadResult::err(capsule::VfsError::WriteError);
    FileManager& files = *vf.kernel_files;
    const Handle os_handle = entry->os_handle;
    const std::string_view bytes(reinterpret_cast<const char*>(encoded->data()),
                                 encoded->size());
    // Pipes and files take host bytes; any other HANDLE (a console, a
    // device) gets WriteFile from a CRT-heap copy, as _write does.
    const HandleType type = files.handle_table().get_type(os_handle);
    const auto write_all = [&]() -> bool {
        if (type == HandleType::Pipe || type == HandleType::File) {
            return files.write_handle_bytes(os_handle, bytes);
        }
        CrtMemoryManager* crt = stdio_arena().memory_manager;
        if (crt == nullptr || bytes.empty()) return bytes.empty();
        const GuestAddr scratch = crt->crt_malloc(bytes.size());
        if (scratch == 0) return false;
        bool ok = crt->guest_memory()
                      .write_bytes(scratch, reinterpret_cast<const u8*>(bytes.data()), bytes.size())
                      .is_ok();
        u32 written = 0;
        ok = ok && files.write_file(os_handle, scratch, static_cast<u32>(bytes.size()), 0, &written) &&
             written == bytes.size();
        crt->crt_free(scratch);
        return ok;
    };
    if (!stdio_host_call(write_all)) {
        if (CrtMemoryManager* crt = stdio_arena().memory_manager) {
            crt->set_errno(get_last_error() == error_codes::ERROR_BROKEN_PIPE
                               ? EPIPE_LOWIO : EBADF_VALUE);
        }
        return ReadResult::err(capsule::VfsError::WriteError);
    }
    // The caller's bytes were consumed, whatever the translation added.
    return ReadResult::ok(src.size());
}

Result<u64, capsule::VfsError> stream_seek(capsule::Vfs& vfs, VfsFile& vf,
                                           i64 offset, capsule::SeekOrigin origin) {
    const capsule::FileHandle handle = stream_handle(vfs, vf);
    vf.end_writing();
    if (!stream_is_kernel(vf)) return vfs.seek(handle, offset, origin);
    vf.kernel_block = 0;
    return Result<u64, capsule::VfsError>::ok(0);
}

i64 kernel_stream_tell(VfsFile& vf) {
    const usize pending = pending_read_ahead(vf) + pending_guest_buffer(vf) +
                          (vf.pushback_valid ? 1u : 0u);
    return vf.kernel_block >= pending ? static_cast<i64>(vf.kernel_block - pending) : 0;
}

}  // namespace vitreo::winapi::crt_stdio_internal

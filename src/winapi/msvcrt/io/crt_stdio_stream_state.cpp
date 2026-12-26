// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_stream_state.cpp
/// @brief VfsFile-level stream primitives and translated transfers.
///
/// Guest-visible FILE cells, VFS read-ahead and the text-mode (CR-LF)
/// translating reads and writes that fread, fgets, fwrite, fputs and the
/// fprintf family share.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/msvcrt_switches.hpp"
#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <vector>

namespace vitreo::winapi::crt_stdio_internal {

u32* guest_stream_cell(VfsFile& vf, GuestAddr offset) {
    if (vf.guest_memory == nullptr || vf.guest_stream == 0) return nullptr;
    return reinterpret_cast<u32*>(
        vf.guest_memory->host_ptr_mut(vf.guest_stream + offset, sizeof(u32)));
}

void release_guest_stream_lock(VfsFile& vf) {
    if (u32* cell = guest_stream_cell(vf, crt_stdio_buffer::kLock)) {
        std::atomic_ref<u32>(*cell).store(0, std::memory_order_release);
    }
}

GuestAddr guest_buffer_ptr(VfsFile& vf) {
    if (vf.guest_memory == nullptr || vf.guest_stream == 0) return 0;
    const GuestAddr cell = vf.guest_stream + crt_stdio_buffer::cells(vf.layout).ptr;
    return crt_stdio_buffer::wide_pointers(vf.layout) ? vf.guest_memory->read_u64(cell).value_or(0)
                                                      : vf.guest_memory->read_u32(cell).value_or(0);
}

void set_guest_buffer_ptr(VfsFile& vf, GuestAddr ptr) {
    if (vf.guest_memory == nullptr || vf.guest_stream == 0) return;
    const GuestAddr cell = vf.guest_stream + crt_stdio_buffer::cells(vf.layout).ptr;
    if (crt_stdio_buffer::wide_pointers(vf.layout)) {
        (void)vf.guest_memory->write_u64(cell, ptr);
    } else {
        (void)vf.guest_memory->write_u32(cell, static_cast<u32>(ptr));
    }
}

usize pending_guest_buffer(VfsFile& vf) {
    if (vf.guest_buffer == 0 || vf.guest_memory == nullptr) return 0;
    const auto public_cells = crt_stdio_buffer::cells(vf.layout);
    auto count = vf.guest_memory->read_u32(
        vf.guest_stream + public_cells.count);
    if (count.is_err() || static_cast<i32>(count.value()) <= 0) return 0;
    return static_cast<usize>(count.value());
}

void clear_guest_buffer_cells(VfsFile& vf) {
    if (vf.guest_buffer == 0 || vf.guest_memory == nullptr) return;
    const auto public_cells = crt_stdio_buffer::cells(vf.layout);
    set_guest_buffer_ptr(vf, vf.guest_buffer);
    (void)vf.guest_memory->write_u32(
        vf.guest_stream + public_cells.count, 0);
    (void)vf.guest_memory->write_u32(
        vf.guest_stream + crt_stdio_buffer::kPushback, 0);
}

namespace {

/// VITREO_STDIO_DIAG=1: print the guest-visible FILE cells at each CRT entry
/// that touches a stream. The x64 MSVC STL filebuf reads the ptr/base cells
/// as 8-byte pointers and copies straight into *ptr, so a stale or foreign
/// value there becomes a wild memcpy in guest code, far from the CRT call.
bool stdio_diag_enabled() {
    return switches::msvcrt::stdio_diag.enabled();
}

} // namespace

void stdio_diag_cells(Marshaler& m, const char* who, GuestAddr stream,
                      GuestAddr ptr_cell, GuestAddr count_cell,
                      GuestAddr base_cell, u64 buffer, u64 capacity) {
    if (!stdio_diag_enabled()) return;
    const u64 ptr = m.read_u64(ptr_cell).value_or(0);
    const u32 count = m.read_u32(count_cell).value_or(0);
    const u64 base = m.read_u64(base_cell).value_or(0);
    const bool wild = buffer != 0 && ptr != 0 &&
                      (ptr < buffer || ptr > buffer + capacity);
    std::fprintf(stderr,
        "[stdio-diag] %s stream=0x%llx caller=0x%llx ptr[0x%llx]=0x%llx "
        "cnt[0x%llx]=%d base[0x%llx]=0x%llx buf=0x%llx cap=%llu%s\n",
        who, static_cast<unsigned long long>(stream),
        static_cast<unsigned long long>(m.guest_return_address()),
        static_cast<unsigned long long>(ptr_cell),
        static_cast<unsigned long long>(ptr),
        static_cast<unsigned long long>(count_cell), static_cast<int>(count),
        static_cast<unsigned long long>(base_cell),
        static_cast<unsigned long long>(base),
        static_cast<unsigned long long>(buffer),
        static_cast<unsigned long long>(capacity),
        wild ? "  <-- PTR OUTSIDE BUFFER" : "");
}

void stdio_diag_vfs(Marshaler& m, const char* who, GuestAddr stream, VfsFile& vf) {
    if (!stdio_diag_enabled()) return;
    const auto public_cells = crt_stdio_buffer::cells(vf.layout);
    stdio_diag_cells(m, who, stream, stream + public_cells.ptr,
                     stream + public_cells.count, stream + public_cells.base,
                     vf.guest_buffer,
                     vf.guest_buffer != 0
                         ? m.read_u32(stream + crt_stdio_buffer::kCapacity)
                               .value_or(0)
                         : 0);
}

/// Raw bytes already fetched from the VFS but not yet handed to the guest.
namespace {
// stdio.h (VC6 and later): #define _IOEOF 0x0010, #define _IOERR 0x0020.
constexpr u32 kIoEof = 0x0010, kIoErr = 0x0020;
void mirror_status_bit(VfsFile& vf, u32 bit, bool value) {
    if (vf.status_memory == nullptr || vf.status_flag == 0) return;
    const auto current = vf.status_memory->read_u32(vf.status_flag);
    if (current.is_err()) return;
    const u32 next = value ? (current.value() | bit) : (current.value() & ~bit);
    if (next != current.value()) (void)vf.status_memory->write_u32(vf.status_flag, next);
}
}  // namespace

void set_stream_eof(VfsFile& vf, bool value) {
    vf.eof_flag = value;
    mirror_status_bit(vf, kIoEof, value);
}

void set_stream_error(VfsFile& vf, bool value) {
    vf.error_flag = value;
    mirror_status_bit(vf, kIoErr, value);
}

usize pending_read_ahead(const VfsFile& vf) {
    return vf.read_ahead.size() - vf.read_ahead_pos;
}

/// Drop any read-ahead, rewind the VFS position to the stream's logical
/// position, and return the handle for direct use.
capsule::FileHandle stream_handle(capsule::Vfs& vfs, VfsFile& vf) {
    // A binary guest buffer advances the raw handle by a whole block. Rewind
    // its unread tail before any host-side seek/read/write observes the file.
    // The per-stream guest lock makes this the same synchronization domain as
    // accelerated fgetc/ungetc.
    GuestStreamLock guest_lock(vf);
    // A HANDLE stream has no position to restore: its buffered input is
    // dropped, as msvcrt drops a pipe stream's buffer (stream_seek).
    const bool kernel = stream_is_kernel(vf);
    const usize guest_pending = pending_guest_buffer(vf);
    if (guest_pending != 0 && !kernel) {
        (void)vfs.seek(vf.raw_handle, -static_cast<i64>(guest_pending),
                       capsule::SeekOrigin::Current);
    }
    clear_guest_buffer_cells(vf);
    vf.pushback_valid = false;

    const usize pending = pending_read_ahead(vf);
    if (pending != 0 && !kernel) {
        (void)vfs.seek(vf.raw_handle, -static_cast<i64>(pending),
                       capsule::SeekOrigin::Current);
    }
    vf.read_ahead.clear();
    vf.read_ahead_pos = 0;
    return vf.raw_handle;
}

/// The handle to WRITE through: stream_handle() plus the append-mode rule
/// that every write lands at end-of-file.
capsule::FileHandle stream_write_handle(capsule::Vfs& vfs, VfsFile& vf) {
    const capsule::FileHandle h = stream_handle(vfs, vf);
    if (vf.append && !stream_is_kernel(vf)) (void)vfs.seek(h, 0, capsule::SeekOrigin::End);
    return h;
}

/// Block-buffered raw read for a stream.
///
/// A UCRT stream is buffered, so `fgetc` costs one host read per block rather
/// than one per byte. Serving each byte with its own `vfs.read` turns an
/// ordinary byte-at-a-time scan of a file into one host call per byte.
usize stream_raw_read(capsule::Vfs& vfs, VfsFile& vf, std::span<u8> dst) {
    constexpr usize kBlockBytes = 64 * 1024;
    usize delivered = 0;
    while (delivered < dst.size()) {
        if (const usize pending = pending_read_ahead(vf); pending != 0) {
            const usize take = std::min(pending, dst.size() - delivered);
            std::memcpy(dst.data() + delivered,
                        vf.read_ahead.data() + vf.read_ahead_pos, take);
            vf.read_ahead_pos += take;
            delivered += take;
            continue;
        }
        const usize want = dst.size() - delivered;
        if (want >= kBlockBytes) {
            // A bulk request gains nothing from staging through the block.
            auto direct = stream_io_read(vfs, vf, dst.subspan(delivered, want));
            const usize got = direct.is_ok() ? direct.value() : 0;
            delivered += got;
            // A pipe read returns what is there; only 0 is end of file.
            if (stream_is_kernel(vf)) vf.kernel_block = 0;
            if (got < want && (!stream_is_kernel(vf) || got == 0)) break; // EOF
            continue;
        }
        vf.read_ahead.assign(kBlockBytes, 0);
        vf.read_ahead_pos = 0;
        auto block = stream_io_read(vfs, vf, std::span<u8>(vf.read_ahead));
        const usize got = block.is_ok() ? block.value() : 0;
        vf.read_ahead.resize(got);
        vf.kernel_block = got;
        if (got == 0) break; // EOF
    }
    return delivered;
}

/// Consume bytes already staged in the guest-visible FILE buffer.
///
/// Bulk stdio and the guest-side fgetc accelerator must share one logical
/// read position.  If fread/fgets bypass this buffer, the raw handle is already
/// at the end of the 64 KiB block and the bulk operation silently skips every
/// unread byte in it.  Draining it here also preserves an ungetc character,
/// which can differ from the byte in the underlying file.
usize drain_guest_character_buffer(VfsFile& vf, std::span<u8> dst) {
    using namespace crt_stdio_buffer;
    if (dst.empty() || vf.guest_buffer == 0 || vf.guest_memory == nullptr) {
        return 0;
    }

    GuestStreamLock stream_lock(vf);
    const auto public_cells = cells(vf.layout);
    const u32 count = vf.guest_memory->read_u32(
        vf.guest_stream + public_cells.count).value_or(0);
    const GuestAddr ptr = guest_buffer_ptr(vf);
    const u32 capacity = vf.guest_memory->read_u32(
        vf.guest_stream + kCapacity).value_or(0);
    if (count == 0 || ptr < vf.guest_buffer ||
        ptr > vf.guest_buffer + capacity ||
        count > vf.guest_buffer + capacity - ptr) {
        return 0;
    }

    const usize take = std::min<usize>(count, dst.size());
    if (vf.guest_memory->read_bytes(ptr, dst.data(), take).is_err()) return 0;
    set_guest_buffer_ptr(vf, ptr + take);
    (void)vf.guest_memory->write_u32(
        vf.guest_stream + public_cells.count,
        count - static_cast<u32>(take));
    if (take != 0) {
        // A pushed-back character is always the first pending byte.
        (void)vf.guest_memory->write_u32(vf.guest_stream + kPushback, 0);
        (void)vf.guest_memory->write_u32(vf.guest_stream + kHasRead, 1);
        vf.has_read_character = true;
        vf.pushback_valid = false;
        set_stream_eof(vf, false);
    }
    return take;
}

namespace {

// Per-FILE state also tracks text-mode CRLF translation. On Windows,
// fopen(...,"r"/"w") (no 'b') performs CRLF<->LF translation; callers
// rely on it for SHA1 stability.
// Helper: text-mode aware read. Translates CRLF->LF as on Windows
// text-mode fread. Returns number of translated bytes delivered into dst.
usize vfs_read_translated_raw(capsule::Vfs& vfs, VfsFile& vf, std::span<u8> dst) {
    if (!vf.text_mode) {
        return stream_raw_read(vfs, vf, dst);
    }
    usize delivered = 0;
    // Scratch holds raw bytes; we may have a pending '\r' from prior call.
    while (delivered < dst.size()) {
        usize want = dst.size() - delivered;
        std::vector<u8> raw(want);
        usize got = stream_raw_read(vfs, vf, std::span<u8>(raw.data(), want));
        if (got == 0) {
            // EOF: emit a deferred standalone CR (no following LF).
            if (vf.pending_cr) {
                dst[delivered++] = '\r';
                vf.pending_cr = false;
            }
            break;
        }
        for (usize i = 0; i < got; ++i) {
            u8 c = raw[i];
            if (vf.pending_cr) {
                // Previous chunk ended on '\r'. Resolve it now.
                vf.pending_cr = false;
                if (c == '\n') {
                    // CRLF -> LF
                    if (delivered < dst.size()) dst[delivered++] = '\n';
                    continue;
                } else {
                    // Lone CR; emit it.
                    if (delivered < dst.size()) dst[delivered++] = '\r';
                    // fall through to handle current c
                }
            }
            if (c == '\r') {
                if (i + 1 < got) {
                    if (raw[i + 1] == '\n') {
                        // Skip CR; emit LF on next iteration.
                        continue;
                    }
                    // Lone CR followed by non-LF; emit it.
                    if (delivered < dst.size()) dst[delivered++] = '\r';
                    continue;
                } else {
                    // CR at end of chunk; defer.
                    vf.pending_cr = true;
                    continue;
                }
            }
            if (delivered < dst.size()) dst[delivered++] = c;
        }
        // If we delivered less than wanted in this chunk (because we
        // dropped CRs), loop and read more raw to fill dst.
        if (got < want) {
            // EOF reached; flush any deferred CR.
            if (vf.pending_cr) {
                if (delivered < dst.size()) dst[delivered++] = '\r';
                vf.pending_cr = false;
            }
            break;
        }
    }
    return delivered;
}

} // namespace

// All byte-oriented reads consume the same one-character pushback slot.
// The C contract guarantees at least one character of pushback, including
// when the underlying VFS read-ahead buffer is at a refill boundary.
usize stdio_vfs_read_translated(capsule::Vfs& vfs, VfsFile& vf, std::span<u8> dst) {
    if (dst.empty()) return 0;

    usize delivered = 0;
    if (vf.pushback_valid) {
        dst[delivered++] = vf.pushback_character;
        vf.pushback_valid = false;
    }
    if (delivered < dst.size()) {
        delivered += drain_guest_character_buffer(
            vf, dst.subspan(delivered));
    }
    if (delivered < dst.size()) {
        delivered += vfs_read_translated_raw(
            vfs, vf, dst.subspan(delivered));
    }
    if (delivered != 0) vf.has_read_character = true;
    // A short read means the stream hit end-of-file. This is the only
    // thing that may set the EOF indicator -- feof() reports this flag
    // and must not infer EOF from position.
    if (delivered < dst.size()) set_stream_eof(vf, true);
    return delivered;
}

namespace {
/// Bytes the guest-side character buffer still holds (fgetc's accelerator).
u32 guest_buffered_bytes(VfsFile& vf) {
    using namespace crt_stdio_buffer;
    if (vf.guest_buffer == 0 || vf.guest_memory == nullptr) return 0;
    GuestStreamLock stream_lock(vf);
    return vf.guest_memory->read_u32(vf.guest_stream + cells(vf.layout).count).value_or(0);
}
}  // namespace

// fgets' read: the bytes repeated one-byte stdio_vfs_read_translated calls
// would deliver, stopping after a '\n' or when @p dst is full. While no
// pushback, staged guest byte or deferred CR is pending, a line is taken from
// the read-ahead block in place -- the text-mode rules are those of
// vfs_read_translated_raw (CRLF -> LF, a lone CR stays) -- so a line costs one
// scan, not a translated read per byte (a 2.6 MB text file took minutes).
// Every other case, and a CR ending the block, takes the one-byte path.
usize stdio_vfs_read_line(capsule::Vfs& vfs, VfsFile& vf, std::span<u8> dst) {
    usize n = 0;
    while (n < dst.size()) {
        const usize pending = pending_read_ahead(vf);
        if (!vf.pushback_valid && !vf.pending_cr && pending != 0 && guest_buffered_bytes(vf) == 0) {
            const u8* p = vf.read_ahead.data() + vf.read_ahead_pos;
            usize i = 0;
            bool line_end = false;
            while (i < pending && n < dst.size()) {
                u8 c = p[i];
                if (vf.text_mode && c == '\r') {
                    if (i + 1 >= pending) break;  // CR ending the block: one-byte path
                    if (p[i + 1] == '\n') {
                        ++i;
                        c = '\n';
                    }
                }
                dst[n++] = c;
                ++i;
                if (c == '\n') {
                    line_end = true;
                    break;
                }
            }
            vf.read_ahead_pos += i;
            if (i != 0) {
                vf.has_read_character = true;
                if (line_end) return n;
                continue;
            }
        }
        u8 ch = 0;
        if (stdio_vfs_read_translated(vfs, vf, std::span<u8>(&ch, 1)) == 0) break;
        dst[n++] = ch;
        if (ch == '\n') break;
    }
    return n;
}

// Text-mode writes must expand LF to CRLF: a stream opened "w" (not "wb")
// is a TEXT stream on Windows, so "a\nb\n" occupies 6 bytes on disk, not
// 4. Writing raw produced LF-only files that every Windows reader -- and
// our own text-mode reader, which already un-translates CRLF -- disagrees
// with. Returns the number of GUEST bytes consumed, not bytes written, so
// fwrite's item count stays correct.
usize stdio_vfs_write_translated(capsule::Vfs& vfs, VfsFile& vf, std::span<const u8> src) {
    if (src.empty()) return 0;
    if (!vf.text_mode) {
        auto res = stream_write(vfs, vf, src);
        return res.is_ok() ? res.value() : 0;
    }
    std::vector<u8> out;
    out.reserve(src.size() + src.size() / 8 + 8);
    for (u8 b : src) {
        if (b == '\n') out.push_back('\r');
        out.push_back(b);
    }
    auto res = stream_write(vfs, vf, std::span<const u8>(out));
    if (!res.is_ok()) return 0;
    // Map bytes-written back to guest bytes consumed. A partial write
    // must not claim more guest bytes than actually made it out.
    usize wrote = res.value();
    if (wrote >= out.size()) return src.size();
    usize guest = 0, emitted = 0;
    for (u8 b : src) {
        const usize step = (b == '\n') ? 2u : 1u;
        if (emitted + step > wrote) break;
        emitted += step; ++guest;
    }
    return guest;
}

} // namespace vitreo::winapi::crt_stdio_internal

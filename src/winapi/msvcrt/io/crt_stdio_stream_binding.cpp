// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_stream_binding.cpp
/// @brief FILE <-> low-io descriptor binding.
///
/// Helpers more than one export family needs: allocating a descriptor number,
/// binding a freshly opened stream to one, creating a guest FILE object, and
/// recognising the standard streams.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/core/marshaler.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "winapi/kernel32/console/console.hpp"
#include "winapi/system/ntdll/sync/critical_section.hpp"
#include "core/memory/guest_memory.hpp"

#include <cstdio>

namespace vitreo::winapi::crt_stdio_internal {

// The Windows CRT owns its stream and low-I/O descriptor tables at
// process scope and synchronizes access to them.  These maps model that
// same shared state, so every exported operation that can observe or
// mutate it must participate in one lock domain.  Recursive locking is
// required because a stdio operation may delegate to another CRT helper.
// Low-level descriptors behind _open/_read/_write, and behind the `_file`
// field of a stream opened by fopen. Declared here because fopen has to
// populate that field (see stdio_bind_stream_descriptor below).
i32 stdio_alloc_fd(CrtStdioManager& mgr) {
    // Native _close releases even descriptors 0-2. Resolve against this
    // manager before examining them, so a previous process cannot donate
    // its closed standard descriptors to this one.
    for (i32 fd = 0; fd <= 2; ++fd) {
        if (std_descriptor(mgr, fd).kind == StdKind::Closed) return fd;
    }
    for (i32 fd = 3; fd < lowio_limit(); ++fd)
        if (!stdio_arena().descriptors.contains(fd)) return fd;
    return -1;
}

void stdio_bind_reused_standard(CrtStdioManager& mgr, i32 fd) {
    if (fd < 0 || fd > 2) return;
    LowIoFd& entry = stdio_arena().descriptors.at(fd);
    FileManager* files = mgr.file_manager();
    if (files != nullptr) (void)stdio_descriptor_handle(files, entry);
    StdDescriptor& desc = std_descriptor(mgr, fd);
    desc.kind = StdKind::Kernel;
    desc.handle = entry.os_handle;
    desc.translation_mode = entry.translation_mode != 0 ? entry.translation_mode
        : (entry.text_mode ? kStdModeText : kStdModeBinary);
    desc.text_eof = false;
    desc.lookahead_valid = false;
    desc.unicode_lookahead.reset();
    desc.pending_output = false;
    stdio_arena().file_manager = files;
    if (auto* console = mgr.console_manager())
        (void)console->set_std_handle(STD_INPUT_HANDLE - static_cast<u32>(fd), entry.os_handle);
}

i32 stdio_open_stream_count() {
    return static_cast<i32>(stdio_arena().files.size()) + 3;
}

bool stdio_stream_slot_available() {
    return stdio_open_stream_count() < stdio_arena().max_streams;
}

GuestAddr stdio_allocate_stream_object(CrtMemoryManager& memory_manager, Marshaler& m,
                                 crt_stdio_buffer::Layout layout) {
    using namespace crt_stdio_buffer;
    const GuestAddr stream = memory_manager.crt_malloc(kStreamObjectBytes);
    if (stream == 0) return 0;
    // crt_malloc recycles freed guest blocks (VITREO_CRT_HEAP_REUSE is on
    // by default), so this object inherits whatever its previous occupant
    // left behind. The x64 MSVC STL reads the ptr/base cells exposed by
    // _get_stream_buffer_pointers as 8-byte pointers and copies straight
    // into *ptr whenever the count cell is positive; a stale function
    // pointer and a stale count there put Ark's filebuf memcpy into
    // .text. Every cell must start in the unbuffered (zero) state.
    for (u64 off = 0; off < kStreamObjectBytes; off += 8) {
        if (m.write_u64(stream + off, 0).is_err()) return 0;
    }
    if (is_legacy(layout)) {
        // _FILEX: the stream lock right after the public FILE, in the state
        // InitializeCriticalSectionAndSpinCount(lock, _CRT_SPINCOUNT) leaves
        // (crt_filex_lock_probe: DebugInfo -1, LockCount -1, SpinCount 0xFA0).
        // A zeroed lock reads as held (LockCount bit 0 clear), so guest
        // EnterCriticalSection on it would wait forever.
        const bool is_64bit = m.cpu_is_64bit();
        const CsLayout& cs = is_64bit ? cs_layout_64 : cs_layout_32;
        const GuestAddr lock = stream + filex_lock_offset(is_64bit);
        const u32 spin = CriticalSectionManager::stored_spin_word(kFilexLockSpinCount, 0);
        const bool ok = is_64bit
            ? m.write_u64(lock + cs.off_debug_info, ~u64{0}).is_ok() &&
              m.write_u64(lock + cs.off_spin_count, spin).is_ok()
            : m.write_u32(lock + cs.off_debug_info, 0xFFFFFFFFu).is_ok() &&
              m.write_u32(lock + cs.off_spin_count, spin).is_ok();
        if (!ok || m.write_u32(lock + cs.off_lock_count, cs_layout::UNLOCKED).is_err()) {
            memory_manager.crt_free(stream);
            return 0;
        }
    }
    return stream;
}

void stdio_initialize_guest_binary_buffer(CrtMemoryManager& memory_manager, Marshaler& m,
                                          GuestAddr stream, VfsFile& file) {
    using namespace crt_stdio_buffer;
    if (file.text_mode) return;
    const GuestAddr buffer =
        memory_manager.crt_malloc(kDefaultBufferBytes);
    if (buffer == 0) return;

    file.guest_memory = &m.memory();
    file.guest_stream = stream;
    file.guest_buffer = buffer;
    const auto public_cells = cells(file.layout);
    if (wide_pointers(file.layout)) {
        (void)m.write_u64(stream + public_cells.ptr, file.guest_buffer);
        (void)m.write_u64(stream + public_cells.base, file.guest_buffer);
    } else {
        (void)m.write_u32(stream + public_cells.ptr, static_cast<u32>(file.guest_buffer));
        (void)m.write_u32(stream + public_cells.base, static_cast<u32>(file.guest_buffer));
    }
    (void)m.write_u32(stream + public_cells.count, 0);
    (void)m.write_u32(stream + kCapacity,
                      static_cast<u32>(kDefaultBufferBytes));
    if (is_legacy(file.layout)) {
        (void)m.write_u32(stream + public_cells.buffer_size,
                          static_cast<u32>(kDefaultBufferBytes));
    }
    (void)m.write_u32(stream + kLock, 0);
    (void)m.write_u32(stream + kHasRead, 0);
    (void)m.write_u32(stream + kPushback, 0);
    (void)m.write_u32(stream + kEof, 0);
    // Publish the marker last: accelerated code cannot enter until
    // every public FILE cell and private sidecar field is initialized. While
    // a thread is inside _lock_file (a freopen), _unlock_file publishes it.
    const auto lock = stdio_arena().stream_locks.find(stream);
    const bool owned = lock != stdio_arena().stream_locks.end() && lock->second->nesting != 0;
    (void)m.write_u32(stream + kMagic, owned ? 0u : kMagicValue);
}

// Give a freshly opened stream a real descriptor and publish it in the
// legacy FILE layout.
//
// `fileno(f)` is a *macro* in both the MSVC and MinGW headers -- it expands
// to `((f)->_file)` and reads the struct directly, so no thunk is involved
// and Vitreo cannot intercept it. The CRT arena hands back zeroed memory,
// which made every fopen'd stream report descriptor 0, i.e. stdin. A guest
// that read a file through _read(fileno(f), ...) then hit stdin and got EOF
// immediately, so the file looked empty and its contents never parsed.
//
//   struct _iobuf { char* _ptr; int _cnt; char* _base; int _flag;
//                   int _file; int _charbuf; int _bufsiz; char* _tmpfname; }
i32 stdio_bind_stream_descriptor(capsule::Vfs& vfs, CrtMemoryManager& memory_manager,
                                 CrtStdioManager& mgr, Marshaler& m, GuestAddr stream,
                                 VfsFile& file) {
    constexpr u32 IOREAD  = 0x0001;
    constexpr u32 IOWRT   = 0x0002;

    LowIoFd entry;
    entry.handle = stream_handle(vfs, file);
    entry.text_mode = file.text_mode;
    // The stream owns the VFS handle. Its descriptor nevertheless
    // closes that same handle when _close is called first.
    entry.owns_handle = false;
    entry.aliased_file = stream;
    entry.win32_access =
        (capsule::has_access(file.access, capsule::AccessMode::Read)
             ? 0x80000000u : 0u) |
        (capsule::has_access(file.access, capsule::AccessMode::Write)
             ? 0x40000000u : 0u);
    const i32 fd = stdio_alloc_fd(mgr);
    if (fd < 0) { memory_manager.set_errno(24); return -1; }
    stdio_arena().descriptors[fd] = entry;
    stdio_bind_reused_standard(mgr, fd);

    if (crt_stdio_buffer::is_legacy(file.layout)) {
        // feof/ferror are _flag macros in the headers such images use.
        file.status_memory = &m.memory();
        const auto public_cells = crt_stdio_buffer::cells(file.layout);
        (void)m.write_u32(stream + public_cells.flag, IOREAD | IOWRT);
        file.status_flag = stream + public_cells.flag;
        (void)m.write_u32(stream + public_cells.file, static_cast<u32>(fd));
    }
    return fd;
}

i32 stdio_standard_stream_index(CrtDataBlock& crt_data, GuestAddr stream) {
    const i32 acrt_index = crt_data.acrt_stream_index(stream);
    if (acrt_index >= 0) return acrt_index;

    // msvcrt's public _iob[] (32-byte FILE on x86, 48-byte on x64).
    return crt_data.legacy_stream_index(stream);
}

GuestAddr stdio_stream_key(CrtDataBlock& crt_data, GuestAddr stream) {
    const i32 index = stdio_standard_stream_index(crt_data, stream);
    return index >= 0 ? standard_stream_key(index) : stream;
}

bool stdio_stream_has_flush(CrtStdioManager& mgr, GuestAddr key) {
    if (key == 0) return false;
    if (key > standard_stream_key(2)) {
        const auto it = stdio_arena().files.find(key);
        return it != stdio_arena().files.end() && it->second.has_flush();
    }
    // stdout has a buffer unless it is a character device; stderr has none.
    const auto index = static_cast<i32>(key - standard_stream_key(0));
    const StdDescriptor& desc = std_descriptor(mgr, index);
    return desc.written &&
           desc.buffered.value_or(index == 1 && !std_is_character_device(mgr, index));
}

FILE* stdio_host_standard_stream(CrtStdioManager& mgr, CrtDataBlock& crt_data,
                                 GuestAddr stream) {
    const i32 idx = stdio_standard_stream_index(crt_data, stream);
    if (idx < 0 || idx > 2) return nullptr;
    if (std_descriptor(mgr, idx).file_closed) return nullptr;
    return std_host_file(mgr, idx);
}

} // namespace vitreo::winapi::crt_stdio_internal

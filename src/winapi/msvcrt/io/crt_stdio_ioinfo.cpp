// SPDX-License-Identifier: LGPL-2.1-only

/// @file crt_stdio_ioinfo.cpp
/// @brief msvcrt.dll's `__pioinfo` data export, kept in step with the
///        descriptor table.
///
/// Code built against msvcrt's internal headers (the DirectX redistributable's
/// d3dx9 / d3dcsx DLLs) reads `_osfhnd(fd)` and `_osfile(fd)` straight out of
/// `__pioinfo[fd >> 5][fd & 31]`. Vitreo's descriptor table stays the
/// authority: after every export that can open, close or re-mode a
/// descriptor the stdio layer rewrites both cells of every slot. Values are
/// msvcrt's (msvcrt_ioinfo_probe fd rows): osfhnd the HANDLE (-1 when closed,
/// -2 for a standard descriptor without a handle), osfile FOPEN 0x01 | FPIPE
/// 0x08 | FNOINHERIT 0x10 | FAPPEND 0x20 | FDEV 0x40 | FTEXT 0x80 (a
/// _dup2 copy drops FNOINHERIT). Guest writes into the cells are not read
/// back.

#include "winapi/msvcrt/io/crt_stdio_registration_internal.hpp"
#include "winapi/msvcrt/memory/crt_memory.hpp"
#include "winapi/msvcrt/runtime/crt_data.hpp"
#include "winapi/system/ntdll/io/file.hpp"
#include "core/memory/guest_memory.hpp"
#include "winapi/kernel32/process/process.hpp"
#include "winapi/system/ntdll/object/handle.hpp"

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>
#include <string_view>

namespace vitreo::winapi::crt_stdio_internal {

namespace {

constexpr u8 FOPEN = 0x01, FEOFLAG = 0x02, FCRLF = 0x04, FPIPE = 0x08, FNOINHERIT = 0x10, FAPPEND = 0x20,
             FDEV = 0x40, FTEXT = 0x80;
constexpr u32 kFileTypeChar = 2, kFileTypePipe = 3;

u8 kind_bits(FileManager* files, Handle handle) {
    if (files == nullptr || handle == 0) return 0;
    const u32 type = files->file_type(handle);
    return type == kFileTypePipe ? FPIPE : type == kFileTypeChar ? FDEV : 0;
}

}  // namespace

bool stdio_export_changes_descriptors(std::string_view name) {
    for (const std::string_view part : {"open", "close", "dup", "pipe", "setmode",
                                        "fileno", "tmpfile", "creat", "osfhandle"}) {
        if (name.find(part) != std::string_view::npos) return true;
    }
    return false;
}

Handle stdio_descriptor_handle(FileManager* files, LowIoFd& entry) {
    if (entry.os_handle == 0 && files != nullptr &&
        entry.handle != capsule::INVALID_FILE_HANDLE) {
        // Made on first request. The CRT opens the HANDLE inheritable unless
        // _O_NOINHERIT (crt_inherit_probe "inherit-flag a=1 b=0").
        const Handle adopted = files->adopt_vfs_handle(
            entry.handle, entry.path, entry.win32_access, entry.owns_handle);
        if (adopted != INVALID_HANDLE) {
            entry.os_handle = adopted;
            if (!entry.noinherit)
                (void)files->handle_table().set_flags(adopted, HandleFlags::Inherit,
                                                      HandleFlags::Inherit);
        }
    }
    return entry.os_handle;
}

std::optional<LowioSlot> stdio_lowio_slot(CrtStdioManager& mgr, i32 fd) {
    FileManager* files = mgr.file_manager();
    auto it = stdio_arena().descriptors.find(fd);
    if (it != stdio_arena().descriptors.end()) {
        LowIoFd& entry = it->second;
        (void)stdio_descriptor_handle(files, entry);
        LowioSlot slot;
        slot.handle = entry.os_handle != 0 ? static_cast<u64>(entry.os_handle) : ~u64{0};
        slot.osfile = static_cast<u8>(FOPEN | (entry.text_mode ? FTEXT : 0) |
                                      (entry.text_eof ? FEOFLAG : 0) |
                                      (entry.pending_cr ? FCRLF : 0) |
                                      (entry.append ? FAPPEND : 0) |
                                      (entry.noinherit ? FNOINHERIT : 0) |
                                      (entry.inherited_kind != 0 ? entry.inherited_kind
                                       : entry.kernel_io ? kind_bits(files, entry.os_handle) : 0));
        return slot;
    }
    if (fd < 0 || fd > 2) return std::nullopt;
    const StdDescriptor& desc = std_descriptor(mgr, fd);
    const u8 text = desc.translation_mode != kStdModeBinary ? FTEXT : 0;
    switch (desc.kind) {
        case StdKind::Closed: return std::nullopt;
        case StdKind::None:
            return LowioSlot{static_cast<u64>(-2), static_cast<u8>(FOPEN | FDEV | text)};
        case StdKind::Console:
            return LowioSlot{desc.handle != 0 ? static_cast<u64>(desc.handle) : static_cast<u64>(-2),
                             static_cast<u8>(FOPEN | FDEV | text)};
        default:
            return LowioSlot{static_cast<u64>(desc.handle),
                             static_cast<u8>(FOPEN | text | kind_bits(files, desc.handle))};
    }
}

namespace {

i32 highest_descriptor() {
    i32 top = 2;
    for (const auto& [fd, entry] : stdio_arena().descriptors) top = std::max(top, fd);
    return top;
}

}  // namespace

// The block (Learn STARTUPINFOW: lpReserved2 "reserved for use by the C
// Run-time"; the Windows SDK UCRT source exec/spawnv.cpp
// accumulate_inheritable_handles; crt_inherit_probe, x86 = x64 but for the
// handle width):
//  * int count, then count osfile bytes, then count HANDLEs at pointer width,
//    unaligned: cbReserved2 = 4 + count * (1 + sizeof(intptr_t));
//  * msvcrt.dll: count is the highest open descriptor + 1 (fd 40 open: 41);
//  * ucrtbase.dll: count starts at the table size (64 per array allocated)
//    and drops while the LAST slot is open (fd 40 open: 64);
//  * a descriptor with FNOINHERIT is passed as osfile 0 and HANDLE -1; every
//    other slot carries its osfile byte and HANDLE as they are, an open
//    descriptor over a non-inheritable HANDLE included (probe "c");
//  * _P_DETACH passes descriptors 0-2 as 0 / -1.
std::optional<std::vector<u8>> stdio_inheritance_block(CrtStdioManager& mgr, bool x64,
                                                       bool ucrt, bool include_std) {
    const i32 top = highest_descriptor();
    std::vector<std::optional<LowioSlot>> slots;
    i32 count = 0;
    if (ucrt) {
        const i32 table = (top / 64 + 1) * 64;
        for (i32 fd = 0; fd < table; ++fd) slots.push_back(stdio_lowio_slot(mgr, fd));
        count = table;
        while (count != 0 && slots[static_cast<usize>(count - 1)].has_value() &&
               slots[static_cast<usize>(count - 1)]->osfile != 0) {
            --count;
        }
        const usize element = 1 + (x64 ? 8u : 4u);
        if (static_cast<usize>(count) >= (0xFFFFu - 4u) / element) return std::nullopt;
    } else {
        for (i32 fd = 0; fd <= top; ++fd) slots.push_back(stdio_lowio_slot(mgr, fd));
        count = top + 1;
        while (count != 0 && !slots[static_cast<usize>(count - 1)].has_value()) --count;
        const usize element = 1 + (x64 ? 8u : 4u);
        if (4u + static_cast<usize>(count) * element > 0xFFFFu) return std::nullopt;
    }
    const usize width = x64 ? 8 : 4;
    std::vector<u8> block(4 + static_cast<usize>(count) * (1 + width), 0);
    const u32 n = static_cast<u32>(count);
    std::memcpy(block.data(), &n, 4);
    for (i32 fd = 0; fd < count; ++fd) {
        const auto& slot = slots[static_cast<usize>(fd)];
        u8 osfile = 0;
        u64 handle = ~u64{0};
        if (slot.has_value() && (slot->osfile & FNOINHERIT) == 0 && (include_std || fd > 2)) {
            osfile = slot->osfile;
            handle = slot->handle;
        }
        block[4 + static_cast<usize>(fd)] = osfile;
        std::memcpy(block.data() + 4 + n + static_cast<usize>(fd) * width, &handle, width);
    }
    return block;
}

// Taking the block over (UCRT source lowio/ioinit.cpp
// initialize_inherited_file_handles_nolock and initialize_stdio_handles_nolock;
// crt_inherit_probe "adopted" / "open" rows for msvcrt.dll and ucrtbase.dll):
//  * an entry is skipped when its HANDLE is -1 or -2, when FOPEN is clear,
//    or when FPIPE is clear and GetFileType says FILE_TYPE_UNKNOWN (a HANDLE
//    that did not reach this process); otherwise osfhnd and the osfile byte
//    are taken as they are (FPIPE over an unknown HANDLE included);
//  * descriptors 0-2 taken over are forced to text (FTEXT); the others come
//    from GetStdHandle as usual.
// Entries past the bytes the block holds are not read (Windows reads past a
// short block and fast-fails, probe "raw bytes7").
void stdio_adopt_inherited(CrtStdioManager& mgr, bool x64) {
    if (stdio_arena().inheritance_adopted) return;
    const std::vector<u8>& block = guest_startup_info().reserved2;
    // Nothing yet: a process without a block, or a call made while the
    // runtime is still setting the process up (asked again next time).
    if (block.empty()) return;
    stdio_arena().inheritance_adopted = true;
    if (block.size() < 4) return;
    i32 count = 0;
    std::memcpy(&count, block.data(), 4);
    if (count <= 0) return;
    const usize width = x64 ? 8 : 4;
    const usize available = (block.size() - 4) / (1 + width);
    // At most the lowio limit; the entries the block really holds.
    const usize n = static_cast<usize>(count);
    const usize usable = std::min({n, static_cast<usize>(lowio_limit()),
                                   block.size() >= 4 + n * (1 + width) ? n : available});
    FileManager* files = mgr.file_manager();
    if (files == nullptr) return;
    const u8* flags = block.data() + 4;
    const u8* handles = block.data() + 4 + n;
    const usize handles_size = block.size() - 4 - std::min(n, block.size() - 4);
    for (usize fd = 0; fd < usable; ++fd) {
        if (fd * width + width > handles_size) break;
        u64 raw = 0;
        std::memcpy(&raw, handles + fd * width, width);
        if (!x64) raw = static_cast<u64>(static_cast<i64>(static_cast<i32>(static_cast<u32>(raw))));
        const u8 osfile = flags[fd];
        if (raw == ~u64{0} || raw == ~u64{1}) continue;
        if ((osfile & FOPEN) == 0) continue;
        const Handle h = static_cast<Handle>(raw);
        if (static_cast<u64>(h) != raw) continue;
        if ((osfile & FPIPE) == 0 && files->file_type(h) == 0) continue;
        if (stdio_arena().descriptors.contains(static_cast<i32>(fd))) continue;
        if (fd <= 2) {
            StdDescriptor& desc = std_descriptor(mgr, static_cast<i32>(fd));
            const HandleType type = files->handle_table().get_type(h);
            desc.kind = type == HandleType::ConsoleInput || type == HandleType::ConsoleOutput
                ? StdKind::Console : StdKind::Kernel;
            desc.handle = h;
            desc.translation_mode = kStdModeText;  // forced FTEXT
            stdio_arena().file_manager = files;
            continue;
        }
        LowIoFd entry;
        entry.os_handle = h;
        entry.owns_handle = true;
        const capsule::FileHandle vfs_file =
            files->handle_table().get_type(h) == HandleType::File ? files->vfs_handle_for(h)
                                                                   : capsule::INVALID_FILE_HANDLE;
        if (vfs_file != capsule::INVALID_FILE_HANDLE && (osfile & (FPIPE | FDEV)) == 0) {
            entry.handle = vfs_file;
            entry.path = files->path_for_handle(h);
        } else {
            entry.kernel_io = true;
        }
        entry.text_mode = (osfile & FTEXT) != 0;
        entry.translation_mode = entry.text_mode ? kStdModeText : kStdModeBinary;
        entry.append = (osfile & FAPPEND) != 0;
        entry.noinherit = (osfile & FNOINHERIT) != 0;
        entry.text_eof = (osfile & FEOFLAG) != 0;
        entry.pending_cr = (osfile & FCRLF) != 0;
        entry.inherited_kind = static_cast<u8>(osfile & (FPIPE | FDEV));
        stdio_arena().descriptors[static_cast<i32>(fd)] = std::move(entry);
    }
}

void stdio_sync_ioinfo(CrtStdioManager& mgr, CrtDataBlock& crt_data,
                       CrtMemoryManager& memory_manager) {
    if (!crt_data.is_initialized()) return;
    GuestMemory& memory = memory_manager.guest_memory();
    const bool x64 = crt_data.guest_64bit();
    const u64 slot = x64 ? 8 : 4;
    const u64 size = CrtDataBlock::ioinfo_size(x64);
    const i32 top = highest_descriptor();
    const auto read_ptr = [&](u64 at) -> u64 {
        return x64 ? memory.read_u64(at).value_or(0) : memory.read_u32(at).value_or(0);
    };
    const auto write_ptr = [&](u64 at, u64 value) {
        if (x64) (void)memory.write_u64(at, value);
        else (void)memory.write_u32(at, static_cast<u32>(value));
    };
    const u32 needed = std::min<u32>(static_cast<u32>(top) / CrtDataBlock::IOINFO_ARRAY_ELTS + 1,
                                     CrtDataBlock::IOINFO_ARRAYS);
    for (u32 a = 0; a < CrtDataBlock::IOINFO_ARRAYS; ++a) {
        const u64 cell = crt_data.pioinfo_addr() + a * slot;
        u64 array = read_ptr(cell);
        if (array == 0 && a < needed) {
            // Arrays are added up to the one a descriptor lands in.
            array = memory_manager.crt_malloc(CrtDataBlock::IOINFO_ARRAY_ELTS * size);
            if (array == 0) return;
            for (u32 i = 0; i < CrtDataBlock::IOINFO_ARRAY_ELTS; ++i) {
                CrtDataBlock::write_closed_ioinfo(memory, array + i * size, x64, false);
            }
            write_ptr(cell, array);
        }
        if (array == 0) continue;
        for (u32 i = 0; i < CrtDataBlock::IOINFO_ARRAY_ELTS; ++i) {
            const i32 fd = static_cast<i32>(a * CrtDataBlock::IOINFO_ARRAY_ELTS + i);
            const auto open = stdio_lowio_slot(mgr, fd);
            const u64 handle = open ? open->handle : ~u64{0};
            const u8 osfile = open ? open->osfile : 0;
            const u64 at = array + i * size;
            write_ptr(at, x64 ? handle : (handle & 0xFFFFFFFFu));
            (void)memory.write_u8(at + slot, osfile);
        }
    }
}

}  // namespace vitreo::winapi::crt_stdio_internal

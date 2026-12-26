// SPDX-License-Identifier: LGPL-2.1-only

/// @file atlthunk.cpp
/// @brief atlthunk.dll: executable thunks whose data lives apart from code.
///
/// Contract (the ATL header atlstdthunk.h that calls these, and the Windows
/// export table: four __stdcall exports):
///  - AtlThunkData_t* AtlThunk_AllocateData(void): a new thunk, NULL when
///    none can be allocated.
///  - void AtlThunk_InitData(AtlThunkData_t*, void* Proc, size_t
///    FirstParameter): calling the thunk's code calls Proc with the first
///    parameter replaced by FirstParameter (ATL puts its CWindowImpl `this`
///    in place of the HWND) and every other argument, the stack and the
///    return address untouched -- a tail jump.
///  - WNDPROC AtlThunk_DataToCode(AtlThunkData_t*): the code address.
///  - void AtlThunk_FreeData(AtlThunkData_t*): releases the thunk.
/// The reason the DLL exists is that the code is never written after it is
/// made executable: the thunk's code reads Proc and FirstParameter from its
/// data slot, so InitData only writes data. Here each 64 KiB chunk is 2048
/// 16-byte code slots (read/execute) followed by 2048 16-byte data slots
/// (read/write) at +32 KiB; slot i's code reads slot i's data.
///  x64:  mov rcx, [rip + data.param] ; jmp [rip + data.proc]
///  x86:  mov eax, [data.param] ; mov [esp+4], eax ; jmp [data.proc]
///        (eax is volatile in __stdcall; [esp+4] is the first argument)

#include "winapi/system/atlthunk/atlthunk.hpp"

#include "winapi/core/marshaler.hpp"
#include "core/memory/guest_memory.hpp"

#include <array>
#include <mutex>
#include <vector>

namespace vitreo::winapi::inline atlthunk {

namespace {

constexpr usize kChunk = 0x10000;
constexpr usize kCodeBytes = kChunk / 2;
constexpr u32 kSlot = 16;
constexpr u32 kSlots = static_cast<u32>(kCodeBytes / kSlot);
/// data slot: +0 FirstParameter, +8 (x86: +4) Proc.

struct Pool {
    std::mutex mutex;
    const GuestMemory* memory = nullptr;
    std::vector<GuestAddr> chunks;
    std::vector<GuestAddr> free_data;
};

Pool& pool() {
    static auto* p = new Pool();
    return *p;
}

std::array<u8, kSlot> slot_code(GuestAddr code, GuestAddr data, bool x64) {
    std::array<u8, kSlot> b{};
    b.fill(0xCC);  // int3 padding
    if (x64) {
        // mov rcx, qword ptr [rip + disp32]
        const i32 d1 = static_cast<i32>(static_cast<i64>(data + 0) - static_cast<i64>(code + 7));
        // jmp qword ptr [rip + disp32]
        const i32 d2 = static_cast<i32>(static_cast<i64>(data + 8) - static_cast<i64>(code + 13));
        const u8 head[] = {0x48, 0x8B, 0x0D};
        for (usize i = 0; i < 3; ++i) b[i] = head[i];
        for (usize i = 0; i < 4; ++i) b[3 + i] = static_cast<u8>(static_cast<u32>(d1) >> (8 * i));
        b[7] = 0xFF; b[8] = 0x25;
        for (usize i = 0; i < 4; ++i) b[9 + i] = static_cast<u8>(static_cast<u32>(d2) >> (8 * i));
    } else {
        const u32 param = static_cast<u32>(data), proc = static_cast<u32>(data + 4);
        b[0] = 0xA1;  // mov eax, [moffs32]
        for (usize i = 0; i < 4; ++i) b[1 + i] = static_cast<u8>(param >> (8 * i));
        b[5] = 0x89; b[6] = 0x44; b[7] = 0x24; b[8] = 0x04;  // mov [esp+4], eax
        b[9] = 0xFF; b[10] = 0x25;  // jmp dword ptr [m32]
        for (usize i = 0; i < 4; ++i) b[11 + i] = static_cast<u8>(proc >> (8 * i));
    }
    return b;
}

/// Caller holds the pool lock.
bool add_chunk(Marshaler& m) {
    auto& p = pool();
    const bool x64 = m.cpu_is_64bit();
    auto& mem = m.memory();
    const GuestAddr base = mem.map_first_fit(0x10800000, kChunk, MemoryProtection::ReadWrite);
    if (base == 0) return false;
    if (!x64 && base + kChunk > 0x100000000ull) {
        (void)mem.unmap_region(base, kChunk);
        return false;
    }
    for (u32 i = 0; i < kSlots; ++i) {
        const GuestAddr code = base + i * kSlot;
        const GuestAddr data = base + kCodeBytes + i * kSlot;
        const auto bytes = slot_code(code, data, x64);
        if (mem.write_bytes(code, bytes.data(), bytes.size()).is_err()) return false;
    }
    if (mem.protect_region(base, kCodeBytes, MemoryProtection::ReadExecute).is_err()) {
        // Keep the code callable even where the host cannot split the
        // chunk's protection.
        (void)mem.protect_region(base, kChunk, MemoryProtection::ReadWriteExecute);
    }
    p.chunks.push_back(base);
    for (u32 i = kSlots; i-- > 0;) p.free_data.push_back(base + kCodeBytes + i * kSlot);
    return true;
}

/// Whether @p data is a slot this DLL handed out. Caller holds the lock.
bool owns(GuestAddr data) {
    for (const GuestAddr c : pool().chunks)
        if (data >= c + kCodeBytes && data < c + kChunk && (data - c) % kSlot == 0) return true;
    return false;
}

void AtlThunk_AllocateData(Marshaler& m) {
    auto& p = pool();
    std::lock_guard lock(p.mutex);
    if (p.memory != &m.memory()) {
        p.memory = &m.memory();
        p.chunks.clear();
        p.free_data.clear();
    }
    if (p.free_data.empty() && !add_chunk(m)) {
        m.set_return(0u);
        return;
    }
    const GuestAddr data = p.free_data.back();
    p.free_data.pop_back();
    (void)m.write_u64(data, 0);
    (void)m.write_u64(data + 8, 0);
    m.set_return(data);
}

void AtlThunk_InitData(Marshaler& m) {
    const GuestAddr data = m.arg_ptr(0);
    const u64 proc = m.arg_ptr(1);
    const u64 first = m.cpu_is_64bit() ? m.arg(2) : m.arg32(2);
    if (data == 0) return;
    if (m.cpu_is_64bit()) {
        (void)m.write_u64(data, first);
        (void)m.write_u64(data + 8, proc);
    } else {
        (void)m.write_u32(data, static_cast<u32>(first));
        (void)m.write_u32(data + 4, static_cast<u32>(proc));
    }
}

void AtlThunk_DataToCode(Marshaler& m) {
    const GuestAddr data = m.arg_ptr(0);
    std::lock_guard lock(pool().mutex);
    m.set_return(data != 0 && owns(data) ? data - kCodeBytes : 0);
}

void AtlThunk_FreeData(Marshaler& m) {
    const GuestAddr data = m.arg_ptr(0);
    auto& p = pool();
    std::lock_guard lock(p.mutex);
    if (data == 0 || !owns(data)) return;
    (void)m.write_u64(data, 0);
    (void)m.write_u64(data + 8, 0);
    p.free_data.push_back(data);
}

constexpr ExportRow<void> kAtlThunkExports[] = {
    row<void, AtlThunk_AllocateData>("AtlThunk_AllocateData", 0, 0),
    row<void, AtlThunk_DataToCode>("AtlThunk_DataToCode", 0, 4),
    row<void, AtlThunk_FreeData>("AtlThunk_FreeData", 0, 4),
    row<void, AtlThunk_InitData>("AtlThunk_InitData", 0, 12),
};

} // namespace

DllExports create_atlthunk_thunks() {
    DllExports exports;
    append_rows(exports, kAtlThunkExports);
    return exports;
}

} // namespace vitreo::winapi::atlthunk

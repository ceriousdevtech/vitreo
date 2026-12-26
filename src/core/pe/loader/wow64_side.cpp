// SPDX-License-Identifier: LGPL-2.1-only

#include "core/pe/loader/wow64_side.hpp"

#include "core/cpu/state/cpu_state.hpp"
#include "core/memory/guest_memory.hpp"

#include <atomic>

namespace vitreo::pe {

namespace {

// Both structures sit below 4 GB on Windows ("peb64 where=below-4g",
// "teb64 where=below-4g"). Windows places them 0x1000 and 0x2000 below their
// 32-bit twins; Vitreo's 32-bit TEB and PEB are packed against the stack and
// each other, so these are placed in free space instead.
constexpr u64 kSearchBase = 0x7F000000;
constexpr u64 kPebSpan = 0x3000;        // PEB64, a gap, then its loader page
constexpr u64 kPebSize = 0x1000;
constexpr u64 kTebSize = 0x2000;
constexpr u64 kStack64Size = 0x4000;    // the thread's 64-bit stack
constexpr u64 kTebSpan = kStack64Size + kTebSize;

constexpr u64 kTeb32Wow64Teb = 0xF70;   // TEB32: the TEB64 address

std::atomic<u64> g_peb64{0};

}  // namespace

u64 wow64_peb_address() noexcept { return g_peb64.load(std::memory_order_relaxed); }

u64 create_wow64_peb(GuestMemory& memory, u64 peb32, u64 image_base,
                     std::string_view image_path,
                     const std::vector<TebModuleInfo>& modules) {
    const u64 peb64 = memory.find_free_gap(kSearchBase, kPebSpan, 0x10000);
    if (peb64 == 0 ||
        memory.map_region(peb64, kPebSize, MemoryProtection::ReadWrite).is_err()) {
        return 0;
    }
    for (u64 offset = 0; offset < kPebSize; offset += 8) {
        (void)memory.write_u64(peb64 + offset, 0);
    }
    // PEB64: BeingDebugged +0x02, ImageBaseAddress +0x10, ProcessHeap +0x30,
    // NumberOfProcessors +0xB8, NtGlobalFlag +0xBC, OSMajorVersion +0x118,
    // OSMinorVersion +0x11C, OSBuildNumber +0x120, OSCSDVersion +0x122,
    // OSPlatformId +0x124. The 32-bit PEB keeps the same values at +0x02,
    // +0x08, +0x18, +0x64, +0x68, +0xA4, +0xA8, +0xAC, +0xAE and +0xB0.
    (void)memory.write_u8(peb64 + 0x02, memory.read_u8(peb32 + 0x02).value_or(0));
    (void)memory.write_u64(peb64 + 0x10, image_base);
    (void)memory.write_u64(peb64 + 0x30, memory.read_u32(peb32 + 0x18).value_or(0));
    (void)memory.write_u32(peb64 + 0xB8, memory.read_u32(peb32 + 0x64).value_or(0));
    (void)memory.write_u32(peb64 + 0xBC, memory.read_u32(peb32 + 0x68).value_or(0));
    (void)memory.write_u32(peb64 + 0x118, memory.read_u32(peb32 + 0xA4).value_or(0));
    (void)memory.write_u32(peb64 + 0x11C, memory.read_u32(peb32 + 0xA8).value_or(0));
    (void)memory.write_u16(peb64 + 0x120, memory.read_u16(peb32 + 0xAC).value_or(0));
    (void)memory.write_u16(peb64 + 0x122, memory.read_u16(peb32 + 0xAE).value_or(0));
    (void)memory.write_u32(peb64 + 0x124, memory.read_u32(peb32 + 0xB0).value_or(0));
    if (!build_peb_loader_data(memory, peb64, /*is_64bit=*/true, image_base,
                               image_path, modules)) {
        (void)memory.unmap_region(peb64, kPebSize);
        return 0;
    }
    g_peb64.store(peb64, std::memory_order_relaxed);
    return peb64;
}

u64 create_wow64_teb(GuestMemory& memory, u64 teb32, u32 process_id, u32 thread_id) {
    const u64 peb64 = wow64_peb_address();
    if (peb64 == 0 || teb32 == 0) return 0;
    const u64 block = memory.find_free_gap(kSearchBase, kTebSpan, 0x10000);
    if (block == 0 ||
        memory.map_region(block, kTebSpan, MemoryProtection::ReadWrite).is_err()) {
        return 0;
    }
    for (u64 offset = 0; offset < kTebSpan; offset += 8) {
        (void)memory.write_u64(block + offset, 0);
    }
    const u64 teb64 = block + kStack64Size;
    // NT_TIB64: ExceptionList +0x00 (the TEB32 address in a WoW64 thread),
    // StackBase +0x08, StackLimit +0x10, Self +0x30; then ClientId +0x40 /
    // +0x48 and ProcessEnvironmentBlock +0x60.
    (void)memory.write_u64(teb64 + 0x00, teb32);
    (void)memory.write_u64(teb64 + 0x08, teb64);
    (void)memory.write_u64(teb64 + 0x10, block);
    // DeallocationStack: the floor of the 64-bit stack's reservation.
    (void)memory.write_u64(teb64 + 0x1478, block);
    (void)memory.write_u64(teb64 + 0x30, teb64);
    (void)memory.write_u64(teb64 + 0x40, process_id);
    (void)memory.write_u64(teb64 + 0x48, thread_id);
    (void)memory.write_u64(teb64 + 0x60, peb64);
    (void)memory.write_u32(teb32 + kTeb32Wow64Teb, static_cast<u32>(teb64));
    return teb64;
}

u64 wow64_teb_of(const GuestMemory& memory, u64 teb32) {
    return teb32 == 0 ? 0 : memory.read_u32(teb32 + kTeb32Wow64Teb).value_or(0);
}

void release_wow64_teb(GuestMemory& memory, u64 teb64) {
    if (teb64 != 0) (void)memory.unmap_region(teb64 - kStack64Size, kTebSpan);
}

void apply_wow64_thread_state(cpu::CpuState& cpu, u64 teb64) {
    if (teb64 == 0) return;
    cpu.seg.gs_desc.base = teb64;
    cpu.gpr.r12 = teb64;
}

}  // namespace vitreo::pe
